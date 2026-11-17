"""Cross-check menu domains, bilingual metadata and literal runtime clamps.

This is an inventory, not a claim that a textual clamp is a global contract:
context-dependent limits and recommended UI subsets need owner review.
"""
from pathlib import Path
import argparse, ast, json, re, shlex

ROOT = Path(__file__).resolve().parents[1]
STR = r'"((?:[^"\\]|\\.)*)"'
ROW = re.compile(r'\{\s*'+STR+r'\s*,\s*((?:'+STR+r'\s*)+),\s*((?:'+STR+r'\s*)+),\s*([A-Z0-9_]+)\s*,\s*((?:'+STR+r'\s*)+|NULL),\s*((?:'+STR+r'\s*)+|NULL)', re.S)
NUM = r'[-+]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][-+]?\d+)?'
PAIR = re.compile(r'^\s*('+NUM+r')\s*(?:\.\.|\.\.\.|–|—)\s*('+NUM+r')\s*$')
PREFIX_PAIR = re.compile(r'^\s*('+NUM+r')\s*(?:\.\.\.|\.\.|–|—)\s*('+NUM+r')(?![\d.])')
ANY_PAIR = re.compile(r'(?<![\w.])('+NUM+r')\s*(?:\.\.\.|\.\.|–|—)\s*('+NUM+r')(?![\d.])')

def enum_keys(v):
    keys={float(x) for x in re.findall(r'(?<![\w.])('+NUM+r')\s*=',v)}
    keys.update(float(x) for x in re.findall(r'(?:^|\|)\s*('+NUM+r')\s*(?=\||$)',v))
    return keys

def value_domain(v):
    # A single contiguous range only. Mixed enumerations/sentinels are reviewed
    # as such, rather than pretending their first interval is the whole domain.
    pairs=list(ANY_PAIR.finditer(v))
    if len(pairs)!=1:return None
    m=pairs[0]
    if enum_keys(v):return None
    return m

def strings(s):
    return ''.join(ast.literal_eval('"'+x+'"') for x in re.findall(STR,s))

def metadata():
    result={}
    for p in sorted((ROOT/'src/client').glob('q2prox_cvar_info*')):
        if p.suffix not in ('.c','.inc'):continue
        text=p.read_text(encoding='utf-8')
        for m in ROW.finditer(text):
            name=m[1]
            result[name]={'file':p.relative_to(ROOT).as_posix(),'line':text.count('\n',0,m.start())+1,
                          'en':strings(m[4]),'ru':strings(m[9]),'desc_en':strings(m[2]),'desc_ru':strings(m[7])}
    return result

def menus():
    result=[]
    for name in ('q2pro-x.menu2','q2pro-x-mp.menu2'):
        p=ROOT/'src/client/ui'/name
        for no,line in enumerate(p.read_text(encoding='utf-8').splitlines(),1):
            if not re.match(r'\s*(range|toggle|pairs|values|strings)\s',line):continue
            tokens=re.findall(r'"(?:[^"\\]|\\.)*"|[^\s]+',line)
            # Menu options consume one argument except the listed switches.
            i=1; opts={}
            flags={'--'+long for short,long in re.findall(r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\}',(ROOT/'src/client/ui/script.c').read_text(encoding='utf-8')) if ':' not in short}
            while i<len(tokens) and tokens[i].startswith('--'):
                k=tokens[i];i+=1
                if k in flags:opts[k]=True
                elif i<len(tokens):opts[k]=tokens[i];i+=1
            pos=tokens[i:]
            if len(pos)<2:continue
            row={'file':p.relative_to(ROOT).as_posix(),'line':no,'kind':tokens[0],'name':pos[1],'opts':opts,'args':pos[2:]}
            if row['kind']=='range' and len(pos)>=4:
                try:row['domain']=[float(pos[2]),float(pos[3])]
                except ValueError:continue
            result.append(row)
    return result

def runtime():
    result={}; registrations={}
    files=list((ROOT/'src').rglob('*.c'))+list((ROOT/'src').rglob('*.inc'))
    reg=re.compile(r'(\w+)\s*=\s*Cvar_Get\(\s*"([^"\n]+)"')
    for p in files:
        t=p.read_text(encoding='utf-8',errors='replace')
        for var,name in reg.findall(t):registrations[(p.parent.as_posix(),var)]=name
    clamp=re.compile(r'\b(Q_clipf|Q_clip|Cvar_ClampValue|Cvar_ClampInteger|avfx_clampf|avfx_clampi)\(\s*(\w+)(?:->(?:value|integer))?\s*,\s*('+NUM+r')[fF]?\s*,\s*('+NUM+r')[fF]?\s*\)')
    for p in files:
        t=p.read_text(encoding='utf-8',errors='replace')
        for m in clamp.finditer(t):
            name=registrations.get((p.parent.as_posix(),m[2]))
            if not name:continue
            item={'file':p.relative_to(ROOT).as_posix(),'line':t.count('\n',0,m.start())+1,'domain':[float(m[3]),float(m[4])],'expression':m[0]}
            if item not in result.setdefault(name,[]):result[name].append(item)
        constants={n:float(v) for n,v in re.findall(r'^\s*#define\s+(\w+)\s+('+NUM+r')[fF]?\s*(?://.*)?$',t,re.M)}
        symbolic=re.compile(r'\b(Cvar_ClampValue|Cvar_ClampInteger|Q_clipf|Q_clip)\(\s*(\w+)(?:->(?:value|integer))?\s*,\s*('+NUM+r'[fF]?|[A-Z_][A-Z_0-9]*)\s*,\s*('+NUM+r'[fF]?|[A-Z_][A-Z_0-9]*)\s*\)')
        for m in symbolic.finditer(t):
            if m[3] not in constants and m[4] not in constants:continue
            name=registrations.get((p.parent.as_posix(),m[2]))
            if not name:continue
            def number(v):return constants[v] if v in constants else float(v.rstrip('fF'))
            try:ds=[number(m[3]),number(m[4])]
            except ValueError:continue
            item={'file':p.relative_to(ROOT).as_posix(),'line':t.count('\n',0,m.start())+1,'domain':ds,'expression':m[0]}
            if item not in result.setdefault(name,[]):result[name].append(item)
        # Common hand-written equivalent: local = cv->value; if local < lo...
        alias=re.compile(r'\b(?:float|double|int)\s+(\w+)\s*=\s*(\w+)\s*\?\s*\2->(?:value|integer)[^;]*;')
        for m in alias.finditer(t):
            name=registrations.get((p.parent.as_posix(),m[2]))
            if not name:continue
            tail=t[m.end():m.end()+500]
            local=re.escape(m[1]);limits={}
            for sign,value in re.findall(r'if\s*\(\s*'+local+r'\s*([<>])\s*('+NUM+r')[fF]?\s*\)\s*'+local+r'\s*=',tail):
                limits.setdefault(sign,float(value))
            if '<' in limits and '>' in limits:
                item={'file':p.relative_to(ROOT).as_posix(),'line':t.count('\n',0,m.start())+1,'domain':[limits['<'],limits['>']],'expression':'local-if clamp: '+m[0]}
                if item not in result.setdefault(name,[]):result[name].append(item)
    return result

def audit():
    meta=metadata();menu=menus();code=runtime();findings=[]
    by_name={}
    for row in menu:by_name.setdefault(row['name'],[]).append(row)
    for name,m in meta.items():
        en,ru=value_domain(m['en']),value_domain(m['ru'])
        if en and ru and [float(en[1]),float(en[2])]!=[float(ru[1]),float(ru[2])]:
            findings.append({'name':name,'kind':'language-domain','metadata':m})
        # Compare explicit enum keys, not numbers in prose/default annotations.
        ek,rk=enum_keys(m['en']),enum_keys(m['ru'])
        if ek and rk and ek!=rk:
            findings.append({'name':name,'kind':'language-enum','metadata':m})
        if not en:continue
        domain=[float(en[1]),float(en[2])]
        row_domains=sorted(set(tuple(x['domain']) for x in by_name.get(name,[]) if 'domain' in x))
        if row_domains and any(list(d)!=domain for d in row_domains):
            findings.append({'name':name,'kind':'menu-metadata','documented':domain,'menus':row_domains,'metadata':m,'runtime':code.get(name,[])})
        if code.get(name) and any(x['domain']!=domain for x in code[name]):
            findings.append({'name':name,'kind':'runtime-metadata','documented':domain,'metadata':m,'runtime':code[name]})
    for name,rows in by_name.items():
        numeric=[m for m in rows if 'domain' in m]
        for row in rows:
            if row['kind']!='pairs' or '--palette' in row['opts']:continue
            vals=[x.strip('"') for x in row['args'][1::2]]
            m=meta.get(name)
            if not m:continue
            keys=enum_keys(m['en'])
            complex_enum=bool(ANY_PAIR.search(m['en']) or re.search(r'\bN\s*=|\bor\b|\+',m['en']))
            if keys and not complex_enum and all(re.fullmatch(NUM,v) for v in vals) and any(float(v) not in keys for v in vals):
                if not row['file'].endswith('mp.menu2'):findings.append({'name':name,'kind':'menu-enum','offered':vals,'metadata':m,'menu':row})
        ds=[x['domain'] for x in code.get(name,[])]
        for row in numeric:
            if ds and not any(row['domain'][0]>=d[0] and row['domain'][1]<=d[1] for d in ds):
                if not row['file'].endswith('mp.menu2'):findings.append({'name':name,'kind':'menu-outside-runtime','menus':[row['domain']],'runtime':code[name]})
    missing=sorted(n for n in by_name if n not in meta)
    return {'metadata_count':len(meta),'menu_rows':len(menu),'menu_cvars':len(by_name),'literal_clamp_cvars':len(code),'findings':findings,'menu_without_exact_metadata':missing,'metadata':meta,'menus':menu,'runtime':code}

if __name__=='__main__':
    a=argparse.ArgumentParser();a.add_argument('--output',required=True);args=a.parse_args()
    result=audit();Path(args.output).parent.mkdir(parents=True,exist_ok=True);Path(args.output).write_text(json.dumps(result,ensure_ascii=False,indent=2),encoding='utf-8')
    print(json.dumps({k:result[k] for k in ('metadata_count','menu_rows','menu_cvars','literal_clamp_cvars')}))
    for f in result['findings']:
        print(f['kind'],f['name'],f.get('documented'),f.get('menus'),[(x['domain'],x['file'],x['line']) for x in f.get('runtime',[])])
