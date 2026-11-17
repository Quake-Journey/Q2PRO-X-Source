#!/usr/bin/env python3
"""Compile the actual ghost state/match/update functions into a focused harness.

No GPU, audio device or game session. Tests both event orders, consumed records,
entity reuse, foreign impacts, debug policy and WFX-independent audio ownership.
Optional PO capture replay uses recorded spawn geometry and server timestamps.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def function(src, name):
    m = re.search(r"^(?:static )?(?:bool|void|ghost_t \*|ghost_hb_bolt_t \*)\s*" + name + r"\([^;]*?\)\s*\{", src, re.M)
    assert m, name
    # Braces inside comments/strings must not influence extraction.
    masked = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"',
                    lambda x: ' ' * len(x[0]), src, flags=re.S)
    start = masked.index('{', m.start()); depth = 1; end = start + 1
    while depth:
        depth += (masked[end] == '{') - (masked[end] == '}'); end += 1
    return src[m.start():end]


def struct(src, name):
    end = src.index('} ' + name + ';') + len(name) + 3
    return src[src.rfind('typedef struct {', 0, end):end]


def capture_cases(paths):
    cases = []
    for path in paths:
        events = []
        for line in Path(path).read_text().splitlines():
            m = re.match(r'\d+ rt=(\d+) ct=-?\d+ sf=-?\d+ (\w+) (.*)', line)
            if m:
                events.append((int(m[1]), m[2], dict(re.findall(r'(\w+)=([^ ]+)', m[3]))))
        for rt, kind, fields in events:
            if kind != 'GHOST_SPAWN': continue
            seq = fields['seq']
            candidates = [(t, f) for t,k,f in events if k == 'IMPACT_CANDIDATE'
                          and f['seq'] == seq and float(f['distance']) < 30]
            if len(candidates) != 1: continue
            server, candidate = candidates[0]
            impact = next((f for t,k,f in events if t == server and k == 'SERVER_IMPACT'), None)
            pred = next((t for t,k,f in events if k == 'PREDICTED_IMPACT' and f['seq'] == seq), None)
            # Logs do not carry authoritative shot IDs. Replay only the same
            # narrow, near-time pairs certified in the capture analysis.
            if not impact or pred is None or abs(server-pred)>150: continue
            origin = [float(x) for x in fields['pos'].split(',')]
            vel = [float(x) for x in fields['vel'].split(',')]
            hit = [float(x) for x in fields['hitpos'].split(',')]
            pos = [float(x) for x in impact['pos'].split(',')]
            cases.append((rt,server,pred,origin,vel,hit,pos))
    return cases


def muzzle_sound_parity(ghost, effects):
    """Compare independent production paths: assets, channels, gain, timing, group."""
    effects = function(effects, 'CL_MuzzleFlash').split('volume = 1.0f - 0.8f * mz.silenced;', 1)[1]
    assets = dict(re.findall(r'(ghost_sfx_\w+)\s*=\s*S_RegisterSound\("([^"\n]+)"\)', ghost))
    pairs = [('ghost_rocket_spawn', 'MZ_ROCKET'),
             ('ghost_rail_spawn', 'MZ_RAILGUN'),
             ('ghost_grenade_spawn', 'MZ_GRENADE'),
             ('ghost_blaster_spawn', 'MZ_BLASTER'),
             ('ghost_hb_spawn', 'MZ_HYPERBLASTER')]
    def sequence(block):
        block = re.sub(r'S_RegisterSound\("([^"\n]+)"\)', lambda m: '"'+m[1]+'"', block)
        result = []
        for call in re.findall(r'S_StartTaggedSound\(([^;]+)\);', block):
            args = [a.strip() for a in call.split(',')]
            if args[0] != 'NULL': continue
            sound = assets.get(args[3], args[3].strip('"'))
            gain = 1.0 if args[4] == 'volume' else float(args[4].rstrip('f'))
            result.append((sound,args[2],gain,args[5],float(args[6].rstrip('f')),args[7]))
        return result
    results = {}
    for name, muzzle in pairs:
        expected = sequence(effects.split('case '+muzzle+':',1)[1].split('break;',1)[0])
        actual = sequence(function(ghost,name))
        assert expected and actual == expected, (muzzle, actual, expected)
        results[muzzle] = actual
    return results


def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--cc', default='gcc'); ap.add_argument('--capture', action='append', default=[])
    args = ap.parse_args(); args.out.mkdir(parents=True, exist_ok=True)
    s = (ROOT/'src/client/ghost.c').read_text()
    t = (ROOT/'src/client/tent.c').read_text()
    parity = muzzle_sound_parity(s, (ROOT/'src/client/effects.c').read_text())
    defs = '\n'.join(re.findall(r'^#define (?:MAX_GHOSTS|GHOST_ROCKET_SPEED|GHOST_TIMEOUT_MS|GHOST_HANDOFF_DIST|GHOST_HANDOFF_TIME|MAX_GHOST_HB_BOLTS|GHOST_HB_BOLT_SPEED|GHOST_HB_BOLT_TIMEOUT)\s+[^\n]+', s, re.M))
    prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <float.h>
typedef float vec3_t[3];
typedef struct { int integer; } cvar_t;
static cvar_t yes={1}, debug={0};
static cvar_t *cl_predict_rockets=&yes, *cl_predict_rockets_explosion=&yes;
static cvar_t *cl_predict_hyperblaster=&yes, *cl_predict_debug=&debug;
static struct { unsigned realtime; } cls;
static struct { struct { bool valid; int number; } frame; } cl;
static struct { int serverframe; } cl_entities[1024];
static int sounds;
static unsigned last_rocket_spawn;
#define EF_ROCKET 1
#define ROCKET_DIAG_XYZ(v) (v)[0],(v)[1],(v)[2]
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
#define VectorMA(a,n,b,c) do { for(int k=0;k<3;k++) (c)[k]=(a)[k]+(n)*(b)[k]; } while(0)
static float DistanceSquared(const vec3_t a,const vec3_t b) {
 float d=0; for(int i=0;i<3;i++)d+=(a[i]-b[i])*(a[i]-b[i]); return d;
}
static float Distance(const vec3_t a,const vec3_t b) {return sqrtf(DistanceSquared(a,b));}
static bool RocketDiag_Enabled(void) { return false; }
#define RocketDiag_Log(...) ((void)0)
static bool ghost_hb_bolt_should_suppress(int n,const vec3_t p) {(void)n;(void)p;return false;}
static void CL_GhostRocketExplosion(const vec3_t p,bool w) {(void)p;(void)w;sounds++;}
static void CL_GhostHBImpact(const vec3_t p,const vec3_t n) {(void)p;(void)n;sounds++;}
'''
    code = prelude + '\n' + defs + '\n' + struct(s,'ghost_t')+'\n'+struct(s,'ghost_hb_bolt_t')
    code += '\nstatic ghost_t ghosts[MAX_GHOSTS];\nstatic ghost_hb_bolt_t ghost_hb_bolts[MAX_GHOST_HB_BOLTS];\n'
    for name in ('ghost_projectile_impact_candidate','ghost_projectile_entity_gone',
                 'ghost_alloc','ghost_hb_bolt_alloc','ghost_projectile_forget_entity',
                 'Ghost_Update','ghost_hb_bolts_update','GhostRocket_ShouldSuppressExplosion',
                 'GhostHB_ShouldSuppressImpact','Ghost_ShouldSuppress'):
        code += '\n'+function(s,name)+'\n'
    code += r'''
static void reset(void) {
 memset(ghosts,0,sizeof(ghosts));memset(ghost_hb_bolts,0,sizeof(ghost_hb_bolts));
 sounds=0;yes.integer=1;debug.integer=0;cls.realtime=10000;
 cl.frame.valid=true;cl.frame.number=40;cl_entities[42].serverframe=40;
}
static void seed(bool hb) {
 if(hb) { ghost_hb_bolt_t *b=&ghost_hb_bolts[0];
  b->active=b->suppressing=b->has_hit=true;b->spawn_time=b->last_update=10000;
  b->seq=1;b->handoff_entnum=42;b->velocity[0]=1000;b->hit_pos[0]=1000;b->hit_dist_sq=1000000;
 } else { ghost_t *g=&ghosts[0];
  g->active=g->suppressing=g->has_hit=true;g->spawn_time=g->last_update=10000;
  g->shot_seq=1;g->handoff_entnum=42;g->velocity[0]=650;g->hit_pos[0]=650;g->hit_dist_sq=422500;
 }
}
static bool server(bool hb,const vec3_t p) {
 bool suppress=hb?GhostHB_ShouldSuppressImpact(p):GhostRocket_ShouldSuppressExplosion(p);
 if(!suppress)sounds++;return suppress;
}
static void update(bool hb) {if(hb)ghost_hb_bolts_update();else Ghost_Update();}
static bool active(bool hb) {return hb?ghost_hb_bolts[0].active:ghosts[0].active;}
static void orders(bool hb) {
 vec3_t p={hb?1000:650,0,0}, foreign={5000,1000,0};
 reset();seed(hb);cls.realtime=10987;assert(!server(hb,p));
 cls.realtime=11001;update(hb);assert(sounds==1&&!active(hb));
 // The same old record cannot silence a second real server event.
 assert(!server(hb,p));assert(sounds==2);
 reset();seed(hb);cls.realtime=11001;update(hb);assert(sounds==1);
 cls.realtime=11030;assert(server(hb,p));assert(sounds==1);
 reset();seed(hb);cls.realtime=11001;assert(!server(hb,p));update(hb);assert(sounds==1);
 reset();seed(hb);cls.realtime=10990;assert(!server(hb,foreign));assert(active(hb));
 // Nearby wall well before this projectile could arrive is not its impact.
 reset();seed(hb);cls.realtime=10100;assert(!server(hb,p));assert(active(hb));
 reset();seed(hb);cls.realtime=11001;update(hb);cls.realtime=12100;
 assert(!server(hb,p));
 for(int d=1;d<=3;d++) {
  reset();seed(hb);cls.realtime=11001;update(hb);debug.integer=d;
  assert(server(hb,p)==(d==3));
 }
 reset();seed(hb);yes.integer=0;cls.realtime=10990;assert(!server(hb,p));assert(active(hb));
 reset();seed(hb);cls.realtime=11001;update(hb);
 // No slot stealing of a predicted impact awaiting authoritative confirmation.
 if(hb)assert(ghost_hb_bolt_alloc()!=&ghost_hb_bolts[0]);else assert(ghost_alloc()!=&ghosts[0]);
 // Authoritative disappearance frees suppression but retains late TE evidence.
 cl.frame.number=41;update(hb);
 if(hb)assert(!ghost_hb_bolts[0].suppressing&&!ghost_hb_bolts[0].handoff_entnum);
 else assert(!Ghost_ShouldSuppress(42,EF_ROCKET,p));
 assert(server(hb,p));
 reset();seed(hb);ghost_projectile_forget_entity(42);assert(!active(hb));
 if(hb)assert(!ghost_hb_bolts[0].suppressing&&!ghost_hb_bolts[0].handoff_entnum);
 else assert(!Ghost_ShouldSuppress(42,EF_ROCKET,p));
 // Fresh shot sharing a wall: consume each local impact once, not a reusable ring.
 reset();seed(hb);cls.realtime=11001;update(hb);
 if(hb){ghost_hb_bolts[1]=ghost_hb_bolts[0];ghost_hb_bolts[1].seq=2;}
 else {ghosts[1]=ghosts[0];ghosts[1].shot_seq=2;}
 assert(server(hb,p));assert(server(hb,p));assert(!server(hb,p));
}
'''
    # Extract and compile actual audio gates, not a parallel handwritten policy.
    for name, needle in [('rail','if (!is_own) /* visual visibility'),
                         ('hb','if (!is_own)\n                S_StartTaggedSound'),
                         ('rocket','if (!is_own) {\n            if (te.type'),
                         ('bullet','if (!is_own) { /* predicted ricochet')]:
        pos=t.index(needle)
        if name in ('rail','hb'): end=t.index(';',pos)+1
        else:
            begin=t.index('{',pos);depth=1;end=begin+1
            while depth:depth+=(t[end]=='{')-(t[end]=='}');end+=1
        block=t[pos:end]
        code+='\nstatic void audio_'+name+'(bool is_own) {\n'+block+'\n}\n'
    stubs=r'''
typedef int weapon_sound_group_t;
static struct { int type; vec3_t pos1,pos2; } te;
static int r,cl_sfx_railg,cl_sfx_lashit,cl_sfx_watrexp,cl_sfx_rockexp,cl_sfx_ric1,cl_sfx_ric2,cl_sfx_ric3;
#define ATTN_NORM 1
#define WSG_RAILGUN 1
#define TE_ROCKET_EXPLOSION_WATER 8
#define blaster_wsg 1
#define CL_ResolveHitscanImpact(...) 1
#define Q_rand() 1
#define S_StartTaggedSound(...) (++sounds)
#define S_StartSound(...) (++sounds)
'''
    code=code.replace('\nstatic void audio_rail',stubs+'\nstatic void audio_rail',1)
    cases=capture_cases(args.capture)
    code+='\nint main(void) { orders(false);orders(true);\n'
    for name in ('rail','hb','rocket','bullet'):
        code+=f'sounds=0;audio_{name}(true);assert(sounds==0);audio_{name}(false);assert(sounds==1);\n'
    for rt,server,pred,origin,vel,hit,pos in cases:
        def vec(v): return '{'+','.join(str(x)+'f' for x in v)+'}'
        code+=f'{{reset();seed(false);ghost_t *g=&ghosts[0];vec3_t start={vec(origin)},vel={vec(vel)},hit={vec(hit)},pos={vec(pos)};\n'
        code+=f'g->spawn_time=g->last_update={rt};VectorCopy(start,g->spawn_origin);VectorCopy(start,g->origin);VectorCopy(vel,g->velocity);VectorCopy(hit,g->hit_pos);g->hit_dist_sq=DistanceSquared(start,hit);\n'
        if pred<server:
            code+=f'cls.realtime={pred+1};Ghost_Update();assert(sounds==1);cls.realtime={server};assert(server(false,pos));\n'
        else:
            code+=f'cls.realtime={server};assert(!server(false,pos));cls.realtime={pred+1};Ghost_Update();\n'
        code+='assert(sounds==1);}\n'
    code+=f'puts("PASS: projectile orders/lifetimes + four actual audio gates + {len(cases)} PO capture shots");return 0;}}\n'
    c=args.out/'projectile_audio.c';exe=args.out/'projectile_audio.exe';c.write_text(code)
    subprocess.run([args.cc,'-std=c11','-O0',str(c),'-o',str(exe),'-lm'],check=True)
    subprocess.run([str(exe)],check=True)
    (args.out/'result.json').write_text(json.dumps(dict(result='PASS',capture_cases=len(cases),captures=args.capture,muzzle_sound_parity=parity),indent=2))


if __name__=='__main__': main()
