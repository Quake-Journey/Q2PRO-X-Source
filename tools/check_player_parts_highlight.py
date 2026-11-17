"""Exercise actual player-overlay submission followed by alias bloom-state selection."""
import argparse,re,shutil,subprocess
from pathlib import Path

def function(text,name):
    m=re.search(r'^(?:static )?[\w *]+\b'+name+r'\([^;]*?\)\s*\{',text,re.M)
    assert m,name
    start=text.index('{',m.start());depth=0
    masked=re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"',lambda m:' '*len(m[0]),text,flags=re.S)
    for i in range(start,len(text)):
        depth+=(masked[i]=='{')-(masked[i]=='}')
        if not depth:return text[m.start():i+1]
    raise AssertionError(name)

def main():
    ap=argparse.ArgumentParser();ap.add_argument('--out',type=Path,required=True);ap.add_argument('--revision');args=ap.parse_args()
    root=Path(__file__).resolve().parents[1]
    vis=(root/'src/client/vis_items.c').read_text('utf-8');mesh=(root/'src/refresh/mesh.c').read_text('utf-8')
    if args.revision:
        vis=subprocess.check_output(['git','show',args.revision+':src/client/vis_items.c'],cwd=root).decode('utf-8')
        mesh=subprocess.check_output(['git','show',args.revision+':src/refresh/mesh.c'],cwd=root).decode('utf-8')
    draw=function(vis,'VI_AddPlayerHighlight')
    weapon=function(vis,'VI_AddPlayerWeaponPartHighlight')
    items=function(vis,'VI_AddHighlightEntity')
    header=(root/'src/client/vis_items.h').read_text('utf-8')
    item_enum=header[header.index('typedef enum {'):header.index('// Highlight style.')]
    enums_extra=item_enum+'\n#define VIS_PLAYER_PART_WEAPON 4\n'
    gate_start='    if (glr.framebuffer_bound '+('&& glr.framebuffer_bloom_on ' if '&& glr.framebuffer_bloom_on && gl_bloom->integer && !strip_bloom' in mesh else '')+'&& gl_bloom->integer && !strip_bloom) {'
    gate=mesh.split(gate_start,1)[1].split('    /* AVFX sky-cross ships:',1)[0]
    gate=gate_start.strip()+gate
    enums=vis[vis.index('typedef enum {'):vis.index('#define VIS_PLAYER_MODE_FIRST')]
    names=sorted(set(re.findall(r'\bcl_vis_\w+',draw+weapon+items))|{'cl_vis_player_parts_no_shell'})
    code=r'''
#include "shared/shared.h"
#include "refresh/refresh.h"
#define VIS_STYLE_SHELL 1
#define VIS_STYLE_TINT 2
#define VIS_STYLE_SHELL_TINT 3
#define COM_DEVELOPER 0
#define GLS_BLOOM_GENERATE BIT_ULL(29)
#define GLS_BLOOM_SHELL BIT_ULL(31)
static struct {int player_drawn,items_classified,item_shell_drawn,item_tint_drawn,item_emit_drawn,item_emit_combined_entities;} s_vi_perf_cur;
static struct {bool committed;} s_team,s_duel;
static const color_t s_ffa_palette[1]={ {.u32=0xffffffff} };
#define FFA_PALETTE_SIZE 1
static entity_t submitted[16];static int nsubmitted;
static void V_AddEntity(const entity_t *e){if(nsubmitted>=16)abort();submitted[nsubmitted++]=*e;}
static const char *VI_PlayerModelNameForEnt(int n){return "male";}
static void VI_GetPlayerModelColor(const char *n,color_t *c,void *p){c->u32=MakeColor(255,255,0,255);}
static bool VI_GetTeamColor(int n,color_t *c){VI_GetPlayerModelColor(NULL,c,NULL);return true;}
static bool VI_GetDuelColor(int n,color_t *c){return VI_GetTeamColor(n,c);}
static bool VI_ParseColor(const char *s,color_t *c){c->u32=MakeColor(100,200,255,255);return true;}
static void VI_GetPlayerPartColor(int n,int part,cvar_t *v,color_t *c){c->u32=MakeColor(30+part*40,200-part*20,50+part*20,255);}
'''+enums+enums_extra+ r'''
static bool s_colors_dirty;
static color_t s_class_rgba[VI_COUNT];
static void VI_RefreshColors(void){}
static struct {int maxclients;} cl={1};
static bool Q2PROX_DemoVisualActive(void){return false;}
static int vi_deathmatch_integer(void){return 0;}
static r_vis_overlay_t queued[8];static int nqueued;
static void V_AddVisOverlay(const r_vis_overlay_t *o){queued[nqueued++]=*o;}
static bool VI_GetExplicitPlayerPartColor(int n,int part,color_t *c){return false;}
static vis_item_class_t VI_ClassifyPlayerWeaponIndex(int n){return VI_WEAPON_SHOTGUN;}
static bool VI_GetItemClassColor(vis_item_class_t n,color_t *c){c->u32=0xff999999;return true;}
'''
    for n in names:code+=f'static cvar_t value_{n};static cvar_t *{n}=&value_{n};\n'
    if 'VI_BloomCategory(' in items:
        code+=function(vis,'VI_BloomCategory')+'\n'
    code+=function(vis,'VI_ScaleColorRGB')+'\n'+function(vis,'VI_PlayerPartModeActive')+'\n'+draw+'\n'+weapon+'\n'+items
    code+='\nstatic uint64_t bloom_state(const entity_t *ent,int enabled,int framebuffer,int lite){\n'
    code+='struct {const entity_t *ent;int framebuffer_bound,framebuffer_bloom_on;} glr={ent,framebuffer,framebuffer};cvar_t bv={.integer=enabled};cvar_t *gl_bloom=&bv;bool strip_bloom=(lite&4)!=0;uint64_t state=0;\n'+gate+'\nreturn state;}\n'
    code+=r'''
static int checks,failures;
#define CHECK(c,msg) do{checks++;if(!(c)){failures++;fprintf(stderr,"FAIL: %s\n",msg);}}while(0)
int main(void){
 entity_t original={.model=1,.alpha=1,.q2prox_contact_entnum=9};
 cl_vis_players_mode->integer=VIS_PLAYER_MODE_MODEL_PARTS;
 cl_vis_players_brightness->value=1;
 cl_vis_player_parts_alpha->value=1;
 cl_vis_player_parts_brightness->value=1;
 cl_vis_player_parts_replace_tint->integer=1;
 cl_vis_player_parts_fullbright->integer=1;
 cl_vis_player_parts_head->integer=cl_vis_player_parts_arms->integer=cl_vis_player_parts_torso->integer=cl_vis_player_parts_legs->integer=1;
 for(int style=0;style<=3;style++){
  cl_vis_players_style->integer=style;nsubmitted=0;VI_AddPlayerHighlight(&original,1);
  const entity_t *part=NULL;
  for(int i=0;i<nsubmitted;i++)if(submitted[i].flags&RF_VIS_PART_TINT)part=&submitted[i];
  CHECK(part!=NULL,"Model+parts must submit the part overlay even with style Off");
  if(!part)continue;
  CHECK(part->q2prox_contact_entnum==0,"Part overlay does not duplicate wounds");
  CHECK(part->vis_part_color[0].u32!=part->vis_part_color[2].u32,"Authored part colors survive submission");
  CHECK((bloom_state(part,2,1,0)&GLS_BLOOM_SHELL)!=0,"Model+parts bloom must not require a legacy shell/tint style");
  CHECK(bloom_state(part,0,1,0)==0,"Global bloom Off remains authoritative");
  CHECK(bloom_state(part,2,0,0)==0,"No MRT bloom without a framebuffer");
  CHECK(bloom_state(part,2,1,4)==0,"Explicit overlay bloom diagnostic still suppresses bloom");
 }
 cl_vis_player_parts_alpha->value=0;
 nsubmitted=0;VI_AddPlayerHighlight(&original,1);
 int zero_alpha_bloom=0;
 for(int i=0;i<nsubmitted;i++)if(submitted[i].flags&RF_VIS_PART_TINT){
  CHECK(submitted[i].alpha==0,"Zero fill alpha remains zero");
  if(bloom_state(&submitted[i],2,1,0)&GLS_BLOOM_SHELL)zero_alpha_bloom++;
 }
 CHECK(zero_alpha_bloom==1,"Zero part alpha must preserve the anatomical bloom source");
 cl_vis_player_parts_alpha->value=1;
 entity_t ordinary={.flags=0},shell={.flags=RF_VIS_SHELL},tint={.flags=RF_VIS_TINT};
 CHECK(!(bloom_state(&ordinary,2,1,0)&GLS_BLOOM_SHELL),"Ordinary meshes are not forced emissive");
 CHECK(bloom_state(&shell,2,1,0)&GLS_BLOOM_SHELL,"Existing shell bloom preserved");
 CHECK(bloom_state(&tint,2,1,0)&GLS_BLOOM_SHELL,"Existing tint bloom preserved");
 for(int no_shell=0;no_shell<=1;no_shell++)for(int replace=0;replace<=1;replace++)for(int style=0;style<=3;style++)for(int gain=1;gain<=5;gain+=4){
  cl_vis_player_parts_no_shell->integer=no_shell;
  cl_vis_player_parts_replace_tint->integer=replace;
  cl_vis_players_style->integer=style;cl_vis_players_brightness->value=gain;
  nsubmitted=0;VI_AddPlayerHighlight(&original,1);
  int shells=0,tints=0,parts=0;
  for(int i=0;i<nsubmitted;i++){
   uint64_t f=submitted[i].flags;
   if(f&(RF_VIS_SHELL|RF_VIS_COMBINED))shells++;
   if(f&(RF_VIS_TINT|RF_VIS_COMBINED))tints++;
   if(f&RF_VIS_PART_TINT)parts++;
  }
  CHECK(parts==1,"Exactly one part overlay, independent of style and outline switch");
  CHECK((shells>0)==(!no_shell&&(style&1)),"Part outline switch suppresses both ordinary and additive legacy shells");
  CHECK((tints>0)==(!replace&&(style&2)),"Replace tint remains independent of outline suppression");
 }
 cl_vis_player_parts_no_shell->integer=1;
 cl_vis_players_mode->integer=VIS_PLAYER_MODE_MODEL;
 cl_vis_players_style->integer=VIS_STYLE_SHELL_TINT;
 nsubmitted=0;VI_AddPlayerHighlight(&original,1);
 CHECK(nsubmitted>0&&(submitted[0].flags&RF_VIS_COMBINED),"Part-only switches do not suppress ordinary Model mode");

 cl_vis_players_mode->integer=VIS_PLAYER_MODE_MODEL_PARTS;
 cl_vis_player_parts_no_shell->integer=1;
 cl_vis_player_parts_replace_tint->integer=1;
 for(int ai=0;ai<3;ai++)for(int bi=0;bi<3;bi++)for(int style=0;style<4;style++){
  float alpha=ai==0?0:ai==1?.15f:1;
  float gain=bi==0?0:bi==1?.5f:1;
  cl_vis_player_parts_alpha->value=alpha;cl_vis_players_brightness->value=gain;
  cl_vis_player_parts_brightness->value=.8f;
  cl_vis_players_style->integer=style;nsubmitted=0;VI_AddPlayerHighlight(&original,1);
  CHECK(nsubmitted==(gain>0?1:0),"Player bloom source survives alpha0, brightness0 still disables it");
  if(nsubmitted){CHECK(fabsf(submitted[0].vis_bloom_gain-gain*.8f)<.00001f,"Player bloom gain independent of alpha");CHECK(submitted[0].alpha==alpha*gain,"Player fill alpha unchanged");}
  nsubmitted=0;VI_AddPlayerWeaponPartHighlight(&original,1,1);
  CHECK(nsubmitted==(gain>0?1:0),"Carried weapon bloom survives alpha0, brightness0 still disables it");
  if(nsubmitted){CHECK(fabsf(submitted[0].vis_bloom_gain-gain*.8f)<.00001f,"Weapon bloom gain independent of alpha");CHECK(submitted[0].alpha==alpha*gain,"Weapon fill alpha unchanged");}
 }
 for(int cls=1;cls<VI_COUNT;cls++)for(int style=0;style<4;style++)for(int batch=0;batch<=1;batch++)for(int bi=0;bi<4;bi++){
  float gains[4]={0,.5f,1,5};float gain=gains[bi];
  cl_vis_items_style->integer=style;cl_vis_overlay_batch->integer=batch;
  cl_vis_items_brightness->value=gain;
  cl_vis_items_alpha->value=.1f;cl_vis_items_shell_alpha->value=.15f;
  s_class_rgba[cls].u32=MakeColor(cls*9,cls*5,cls*3,255);
  nsubmitted=nqueued=0;VI_AddHighlightEntity(&original,cls);
  CHECK((nsubmitted+nqueued>0)==(gain>0&&style>0),"Every pickup class respects style and brightness");
  for(int i=0;i<nsubmitted;i++)CHECK(submitted[i].vis_bloom_gain==gain,"Every pickup/weapon ordinary,combined,additive pass carries gain");
  for(int i=0;i<nqueued;i++)CHECK(queued[i].bloom_gain==gain,"Instanced pickup queue carries the same gain");
 }
 printf("Player parts submission/bloom: %d checks, %d failures\n",checks,failures);return failures?1:0;
}
'''
    args.out.mkdir(parents=True,exist_ok=True)
    c=args.out/'player_parts.c';exe=args.out/'player_parts.exe';c.write_text(code,encoding='utf-8')
    cc=shutil.which('gcc') or shutil.which('clang');assert cc
    subprocess.run([cc,'-std=c11','-O0','-DUSE_CLIENT=1','-DUSE_LITTLE_ENDIAN=1','-I',str(root/'inc'),str(c),'-o',str(exe)],check=True)
    result=subprocess.run([str(exe)],capture_output=True,text=True)
    (args.out/'result.txt').write_text(result.stdout+result.stderr,encoding='utf-8');print(result.stdout+result.stderr);return result.returncode
if __name__=='__main__':raise SystemExit(main())
