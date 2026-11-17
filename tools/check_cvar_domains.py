"""Fail a build on unreviewed menu/help/runtime numeric-domain drift."""
from pathlib import Path
import argparse, json, math, re, struct, sys
import audit_cvar_domains as audit

ROOT = audit.ROOT
parser = argparse.ArgumentParser()
parser.add_argument('--output')
parser.add_argument('--native-log')
args = parser.parse_args()
r = audit.audit()
contract = json.loads((ROOT/'tools/data/hf4_domain_corrections.json').read_text(encoding='utf-8'))
errors=[]; reviewed=[]

for n,expected in contract['metadata'].items():
    actual=r['metadata'].get(n)
    if not actual or actual['en']!=expected['values_en'] or actual['ru']!=expected['values_ru']:
        errors.append('Reviewed bilingual domain changed: '+n)
for n,expected in contract['menu_bounds'].items():
    rows=[x for x in r['menus'] if x['name']==n and x['kind']=='range']
    if not rows or any(x.get('domain')!=list(map(float,expected)) for x in rows):
        errors.append('Reviewed slider domain changed: '+n)

context={
 'cl_avfx_render_lod_wu': ('Different effect paths', {(0,100000),(128,32768),(256,4096)}),
 'cl_avfx_stars_brightness': ('some rendering paths saturate at 3', {(0,10),(0,3)}),
 'cl_avfx_stars_bloom_intensity': ('some rendering paths saturate at 3', {(0,5),(0,3)}),
 'cl_avfx_stars_bloom_threshold': ('some rendering paths saturate at 3', {(0,5),(0,3)}),
 'cl_avfx_stars_real_brightness': ('some rendering paths saturate at 3', {(0,5),(0,3)}),
 'cl_avfx_rain_puddle_reflection_distort': ('SSR strength saturates at 1', {(0,1),(0,4)}),
 'cl_avfx_meteor_brightness': ('trail saturates at 4', {(0,6),(0,4)}),
 'cl_avfx_meteor_size': ('0.1..4', {(0.1,4),(0.25,4)}),
 'cl_it_warn_s': ('0 disables the warning', {(0,600),(1,600)}),
}
for f in r['findings']:
    n=f['name']; kind=f['kind']; ok=False; why=''
    if kind=='menu-metadata':
        lo,hi=f['documented']
        rows=[m for m in r['menus'] if m['name']==n and 'domain' in m]
        ok=all(lo<=a<=b<=hi for a,b in f['menus'])
        ok=ok and all('at your own risk' in m['opts'].get('--status','') and
                      'на свой страх и риск' in m['opts'].get('--status-ru','') for m in rows)
        why='UI subset; explicit extended-console warning in both menu hints'
    elif kind=='runtime-metadata' and n in context:
        note,ds=context[n]
        meta=r['metadata'][n]
        ok={tuple(x['domain']) for x in f['runtime']}==ds and note in (meta['en']+' '+meta['desc_en'])
        why='Documented context-dependent saturation; exact code domains reviewed'
    if ok:reviewed.append({'name':n,'kind':kind,'reason':why})
    else:errors.append(kind+': '+n)

for row in r['menus']:
    if 'domain' not in row:continue
    lo,hi=row['domain'];step=float(row['args'][2]) if len(row['args'])>2 else (hi-lo)/10
    if not all(map(math.isfinite,[lo,hi,step])) or lo>=hi or step<=0:
        errors.append('Invalid slider numbers: '+row['name'])
    for lang in ('--status','--status-ru'):
        if not row['opts'].get(lang):errors.append('Missing menu hint '+lang+': '+row['name'])

for n in r['menu_without_exact_metadata']:
    # The item timer families are expanded in q2prox_cvar_info_q2prox.c;
    # MAPGEN's dead UI block is excluded by USE_MAPGEN=0 in this client.
    if not n.startswith('cl_it_') and n!='mapgen_fidelity':errors.append('Undocumented menu cvar: '+n)

native=None
if args.native_log:
    text=Path(args.native_log).read_text(encoding='utf-8',errors='replace')
    # The engine logger applies Q_charascii to every byte (including tabs).
    # Compare its exact representation, retaining all numeric domains verbatim.
    def logged(s):
        def char(b):
            if b in (10,13,32):return chr(b)
            b&=127
            return chr(b) if 32<=b<127 else '[' if b==16 else ']' if b==17 else '.'
        return ''.join(map(char,s.encode('utf-8')))
    def f32(n):return format(struct.unpack('f',struct.pack('f',float(n)))[0],'.9g')
    checked=0
    for n,x in r['metadata'].items():
        expected=logged('DOMAIN_META\t'+n+'\t'+x['en']+'\t'+x['ru'])
        if expected not in text:errors.append('Native metadata: '+n)
        else:checked+=1
    for n,x in contract['menu_bounds'].items():
        rows=[row for row in r['menus'] if row['name']==n and 'domain' in row]
        for row in rows[:1]:
            lo,hi=row['domain'];step=float(row['args'][2]) if len(row['args'])>2 else (hi-lo)/10
            expected=logged('\t'+n+'\t'+f32(lo)+'\t'+f32(hi)+'\t'+f32(step))
            if expected not in text:errors.append('Native menu: '+n)
    if 'DOMAIN_DONE' not in text:errors.append('Native inventory incomplete')
    native={'metadata_verified':checked,'compiled_metadata_rows':len(re.findall('DOMAIN_META[.\t]',text)),
            'parsed_slider_rows':len(re.findall('DOMAIN_MENU[.\t]',text))}

report={'status':'FAIL' if errors else 'PASS','metadata':r['metadata_count'],'menu_rows':r['menu_rows'],
        'menu_cvars':r['menu_cvars'],'static_clamp_cvars':r['literal_clamp_cvars'],
        'reviewed_corrections':len(contract['metadata']),'reviewed_exceptions':reviewed,
        'errors':errors,'native':native,
        'limits':'Static extraction covers literal clamps and nearby local if clamps. Compound, generated and driver/server-dependent domains require their owning code review; this is not a proof of all possible runtime configurations.'}
if args.output:Path(args.output).write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8')
print(json.dumps({k:report[k] for k in ('status','metadata','menu_rows','menu_cvars','static_clamp_cvars','reviewed_corrections','errors','native')},ensure_ascii=False))
sys.exit(bool(errors))
