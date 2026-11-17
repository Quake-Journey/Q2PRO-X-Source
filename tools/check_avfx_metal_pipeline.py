#!/usr/bin/env python3
"""Execute actual catalog -> owner Resolve -> renderer UBO publication in C.

GL is deliberately stubbed out; this proves values and the unchanged 15-vec4
layout, not pixels or compile time. Controlled RED variants mutate only the
extracted disposable C translation unit, never the worktree or PO configs.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]
FIELDS=('metalness','conductor_strength','reflection_strength','oxidation')


def block(text,start):
    start=text.index('{',start)
    depth=0
    # Mask comment/string braces without moving offsets.
    masked=re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"',
                  lambda m:' '*len(m[0]),text,flags=re.S)
    for end in range(start,len(text)):
        depth+=(masked[end]=='{')-(masked[end]=='}')
        if depth==0:
            return text[start:end+1]
    raise ValueError('Unclosed production block')


def generate():
    rh=(ROOT/'inc/refresh/refresh.h').read_text(encoding='utf-8')
    end=rh.index('} r_avfx_coverings_layer_t;')+len('} r_avfx_coverings_layer_t;')
    snapshot=rh[rh.rfind('typedef struct',0,end):end]
    header=(ROOT/'src/client/avfx_surface_coverings.h').read_text(encoding='utf-8')
    header=re.sub(r'^#include[^\n]*','',header,flags=re.M)
    owner=(ROOT/'src/client/avfx_surface_coverings.c').read_text(encoding='utf-8')
    owner=re.sub(r'^#include "(client|avfx|avfx_surface_coverings)\.h"[^\n]*','',owner,flags=re.M)
    refresh=(ROOT/'src/refresh/avfx_surface_materials.c').read_text(encoding='utf-8')
    pos=refresh.index('const int cov_fi = 6;')
    publish=block(refresh,refresh.rfind('{',0,pos))
    return r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <stdint.h>
#include <stdarg.h>
#define MAX_QPATH 64
#define CVAR_ARCHIVE 1
#define CVAR_Q2PROXCFG_LOCAL 2
#define FROM_CODE 0
#define FROM_MENU 1
#define Q_snprintf snprintf
#define Com_Printf(...) ((void)0)
typedef enum { qfalse, qtrue } qboolean;
typedef struct { float value; int integer; const char *default_string; char name[128]; } cvar_t;
static cvar_t registry[128]; static int registered;
static cvar_t *Cvar_Get(const char *name,const char *def,int flags) {
    for(int i=0;i<registered;i++) if(!strcmp(registry[i].name,name))return &registry[i];
    cvar_t *v=&registry[registered++]; strcpy(v->name,name);v->default_string=def;
    v->value=strtof(def,NULL);v->integer=(int)v->value;return v;
}
static void Cvar_SetByVar(cvar_t *v,const char *s,int from){v->value=strtof(s,NULL);v->integer=(int)v->value;}
static void Cvar_SetInteger(cvar_t *v,int x,int from){v->value=x;v->integer=x;}
static void Cmd_AddCommand(const char *name,void (*f)(void)){}
''' + snapshot+'\n'+header+'\n'+owner+r'''
typedef float vec4_t[4];
static struct { struct { vec4_t avfx_surfmat_cov[2][15];vec4_t avfx_surfmat_cov_shared;vec4_t avfx_metal_controls[2]; }u_block; }gls;
static struct {r_avfx_coverings_layer_t coverings[2];int coverings_order;int quality;}s_snapshot;
static unsigned s_resident_mask=128;
static int s_fam_layer_base[7]={0,0,0,0,0,0,9};
static int s_fam_layer_count[7]={0,0,0,0,0,0,23};
#define SURFMAT_FAMILY_COVERINGS 128
static void publish(void)
''' + publish+r'''
static int failures,checks;
static void check(bool ok,const char *msg){checks++;if(!ok){failures++;if(failures<10)puts(msg);}}
int main(void) {
    CL_AVFX_SurfaceCoverings_RegisterCvars();
    check(CL_AVFX_SurfaceCoverings_RecipeCount()==160,"catalog count");
    check(CL_AVFX_SurfaceCoverings_CategoryCount()==10,"category count");
    check(sizeof(gls.u_block.avfx_surfmat_cov)==2*15*16,"UBO size");
    for(int side=0;side<2;side++) {
        s_cv[side].master->integer=1;
        for(int id=1;id<=160;id++) {
            CL_AVFX_SurfaceCoverings_SetMaterial(side,id);
            CL_AVFX_SurfaceCoverings_Resolve(s_snapshot.coverings,&s_snapshot.coverings_order);
            const q2px_coverings_recipe_t *r=CL_AVFX_SurfaceCoverings_Recipe(side,id);
            const r_avfx_coverings_layer_t *s=&s_snapshot.coverings[side];
            publish();
            check(s->material==id,"selected id");
            check(s->basis_layer==r->basis,"basis resolve");
            check(gls.u_block.avfx_surfmat_cov[side][0][3]==r->basis+9,"resident basis offset");
            check(s->recipe_metalness==r->metalness,"metalness resolve");
            check(s->recipe_conductor_strength==r->conductor_strength,"conductor resolve");
            check(s->recipe_reflection_strength==r->reflection_strength,"reflection resolve");
            check(s->recipe_oxidation==r->oxidation,"oxidation resolve");
            const float want[4]={r->metalness,r->conductor_strength,r->reflection_strength,r->oxidation};
            for(int k=0;k<4;k++){
                check(gls.u_block.avfx_surfmat_cov[side][11+k][3]==want[k],"optics UBO scalar");
                if(id<=128)check(want[k]==0,"legacy optics exactly zero");
                for(int c=0;c<3;c++)check(gls.u_block.avfx_surfmat_cov[side][11+k][c]==r->palette[k][c],"palette unchanged");
            }
            if(id>128)check(r->category==9 && r->basis>=20 && r->basis<23,"metal membership");
        }
        for(int bad=-10;bad<=175;bad++) {
            CL_AVFX_SurfaceCoverings_SetMaterial(side,bad);
            check(CL_AVFX_SurfaceCoverings_SelectedMaterial(side)==(bad<1?1:bad>160?160:bad),"material clamp");
        }
    }
    for(int side=0;side<2;side++) {
        cvar_t *controls[3]={s_cv[side].metal_reflection,s_cv[side].metal_anisotropy,s_cv[side].metal_antialias};
        float inputs[7]={-9,0,.25f,1,2,9,NAN};
        float expected[7]={0,0,.25f,1,2,2,1};
        for(int c=0;c<3;c++) {
            check(controls[c]->value==1,"metal control default");
            for(int j=0;j<7;j++) {
                controls[c]->value=inputs[j];
                CL_AVFX_SurfaceCoverings_Resolve(s_snapshot.coverings,&s_snapshot.coverings_order);publish();
                check(gls.u_block.avfx_metal_controls[side][c]==expected[j],"metal control live clamp/UBO");
                check(gls.u_block.avfx_metal_controls[1-side][c]==1,"metal layer independence");
            }
            controls[c]->value=2;cov_reset_layer_(side);
            check(controls[c]->value==1,"metal control layer reset");
        }
    }
    s_resident_mask=0;publish();
    for(int side=0;side<2;side++)for(int lane=0;lane<3;lane++)
        check(gls.u_block.avfx_surfmat_cov[side][0][lane]==0,"missing family must disable lanes");
    printf("%d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
'''


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument('--out',type=Path,required=True)
    ap.add_argument('--red',action='store_true')
    args=ap.parse_args()
    args.out.mkdir(parents=True,exist_ok=True)
    code=generate()
    cases=[('green',code,0)]
    if args.red:
        for field in FIELDS:
            original=f'o->recipe_{field} = clampf_(r->{field}, 0.0f, 1.0f);'
            assert original in code
            cases.append(('resolve-'+field,code.replace(original,f'o->recipe_{field} = 0.0f;'),1))
        for n,field in enumerate(FIELDS):
            original=f'v[{11+n}][3] = c->recipe_{field};'
            assert original in code
            cases.append(('ubo-'+field,code.replace(original,f'v[{11+n}][3] = 0.0f;'),1))
    for name,variant,expected in cases:
        c=args.out/'pipeline.c';exe=args.out/'pipeline.exe'
        c.write_text(variant,encoding='utf-8')
        r=subprocess.run(['gcc','-std=gnu11','-O1','-I',str(ROOT/'src/client'),str(c),'-o',str(exe)],capture_output=True,text=True)
        if r.returncode:
            print(r.stdout,r.stderr);return 1 # compiler error is never RED proof
        run=subprocess.run([str(exe)],capture_output=True,text=True)
        print(name,run.stdout.strip())
        if run.returncode!=expected:
            return 1
    return 0


if __name__=='__main__':
    sys.exit(main())
