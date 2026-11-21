"""Execute production postprocess routing and scene-allocation predicates together.

The display-gamma-only path used to request a composite while allocating no
scene texture. Keep a real call-site predicate, not a duplicate Python oracle.
"""
import argparse
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=Path, required=True)
    args = ap.parse_args()
    main_c = (ROOT/'src/refresh/main.c').read_text('utf-8')
    texture = (ROOT/'src/refresh/texture.c').read_text('utf-8')
    begin = re.search(r'(?:static )?bool GL_NeedPostProcess\(void\)\n\{', main_c)
    end = main_c.index('\n}', begin.end()) + 2
    route = main_c[begin.start():end]
    allocation = re.search(r'bool need_scene = .*?;', texture, re.S).group(0)
    header = (ROOT/'src/refresh/gl.h').read_text('utf-8')
    effects = '\n'.join(re.findall(r'static inline int R_Effective(?:Bloom|RenderScale|Waterwarp)\(void\)\n\{[^}]*\}',header))
    mode_enum = re.search(r'typedef enum \{[^}]+\} esports_mode_t;', (ROOT/'inc/client/esports.h').read_text('utf-8')).group()
    cvars = sorted(set(re.findall(r'\b(gl_\w+)->', route + allocation + effects)))
    avfx = sorted(set(re.findall(r'\bavfx_\w+', allocation)))
    prefix = '''
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef struct { int integer; float value; } cvar_t;
static struct { bool true_hdr_surface; } gl_static;
static bool gamma_on, postfx_on, hdr_on, lens_on, grass_on;
static bool GL_DisplayGammaActive(void) { return gamma_on; }
static bool GL_PostFxActive(void) { return postfx_on; }
static bool GL_HDRSceneActive(void) { return hdr_on; }
static bool CL_AVFX_NeedRainLensPostprocess(void) { return lens_on; }
static bool R_AvfxGrass_SSAAWanted(void) { return grass_on; }
'''
    prefix += '\n'.join(f'static cvar_t v_{v}, *{v} = &v_{v};' for v in cvars)
    prefix += '\n' + '\n'.join(f'static bool {v};' for v in avfx)
    prefix += '\n' + mode_enum + '\nstatic esports_mode_t cl_esports_mode;\n' + effects
    reset = '\n'.join(f'memset(&v_{v}, 0, sizeof(v_{v}));' for v in cvars)
    reset += '\ncl_esports_mode=ESPORTS_OFF; gl_post_contrast->value=1; gl_render_scale->integer=100;\n'
    reset += 'gamma_on=postfx_on=hdr_on=lens_on=grass_on=gl_static.true_hdr_surface=false;\n'
    reset += '\n'.join(f'{v}=false;' for v in avfx)
    cases = [
        ('neutral direct', '', False),
        ('display gamma only / PO factory default', 'gamma_on=true;', True),
        ('standalone postfx', 'postfx_on=true;', True),
        ('true HDR output only', 'gl_static.true_hdr_surface=true;', True),
        ('HDR scene', 'hdr_on=true;', True),
        ('sharpen only', 'gl_sharpen->value=.2f;', True),
        ('grading profile', 'gl_post_profile->integer=1;', True),
        ('contrast only', 'gl_post_contrast->value=1.01f;', True),
        ('vibrance only', 'gl_post_vibrance->value=.1f;', True),
        ('temperature only', 'gl_post_temperature->value=.1f;', True),
        ('rain lens', 'lens_on=true;', True),
        ('grass supersampling', 'grass_on=true;', True),
        ('render scale only', 'gl_render_scale->integer=200;', True),
        ('bloom only', 'gl_bloom->integer=1;', True),
        ('maximum discards render scale/bloom/warp', 'cl_esports_mode=ESPORTS_MAXIMUM; gl_bloom->integer=2; gl_render_scale->integer=150; gl_waterwarp->integer=1;', False),
        ('balance discards bloom', 'cl_esports_mode=ESPORTS_BALANCED; gl_bloom->integer=2;', False),
        ('maximum preserves display gamma', 'cl_esports_mode=ESPORTS_MAXIMUM; gamma_on=true;', True),
        ('water warp only', 'gl_waterwarp->integer=1;', True),
    ] + [(v, f'{v}=true;', True) for v in avfx]
    tests = '\n'.join(f'reset(); {setup} check("{name}", {str(expected).lower()});'
                      for name, setup, expected in cases)
    source = prefix + '\n' + route + '\nstatic bool allocate(void) {\n' + allocation + '''
return need_scene;
}
static void reset(void) {
''' + reset + '''
}
static int failures;
static void check(const char *name, bool expected) {
    bool scene=allocate(), post=GL_NeedPostProcess();
    bool ok=scene==expected && (!post || scene);
    printf("%s: %s (post=%d scene=%d)\\n", ok?"PASS":"FAIL",name,post,scene);
    failures += !ok;
}
int main(void) {
''' + tests + '\nreturn failures ? 1 : 0;\n}\n'
    args.out.mkdir(parents=True, exist_ok=True)
    cfile, exe = args.out/'scene_allocation.c', args.out/'scene_allocation.exe'
    cfile.write_text(source, encoding='utf-8')
    subprocess.run(['gcc', '-std=c11', '-O2', str(cfile), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
