"""Native regression test of the production slider mouse handler."""
import argparse,json,re,subprocess
from pathlib import Path
from audit_cvar_domains import ROOT,menus
p=argparse.ArgumentParser();p.add_argument('--build',type=Path,required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--before');a=p.parse_args()
a.out.mkdir(parents=True,exist_ok=True)
domains=set()
for row in menus():
 if 'domain' in row:
  lo,hi=row['domain'];step=float(row['args'][2]) if len(row['args'])>2 else (hi-lo)/10
  domains.add((lo,hi,step))
(a.out/'slider_cases.inc').write_text('\n'.join('{'+','.join(f'{x:.12g}' for x in d)+'},' for d in sorted(domains)),encoding='ascii')
entry=next(e for e in json.loads((a.build/'compile_commands.json').read_text()) if e['file'].replace('\\','/').endswith('/src/client/ui/ui.c'))
tokens=[x or y for x,y in re.findall(r'"([^"]*)"|(\S+)',entry['command'])];opts=[];it=iter(tokens[1:])
for t in it:
 if t in ('-o','-MF','-MQ'):next(it);continue
 if t in ('-MD','-c') or t.endswith('ui.c'):continue
 opts.append(t)
if a.before:
 old=a.out/'menu.c';old.write_bytes(subprocess.check_output(['git','show',a.before+':src/client/ui/menu.c'],cwd=ROOT));opts.append(f'-DMENU_SOURCE="{old.as_posix()}"')
exe=a.out/'slider_domains.exe'
subprocess.run([tokens[0],*opts,'-flto','-I'+str(ROOT/'src/client/ui'),'-I'+str(a.out),'-ffunction-sections','-fdata-sections',str(ROOT/'tests/test_slider_domains.c'),str(ROOT/'src/shared/shared.c'),'-Wl,--gc-sections','-o',str(exe)],cwd=entry['directory'],check=True)
r=subprocess.run([str(exe)],capture_output=True,text=True)
(a.out/'result.json').write_text(json.dumps({'before':a.before,'returncode':r.returncode,'output':r.stdout+r.stderr},indent=2),encoding='utf-8');print(r.stdout+r.stderr)
assert r.returncode==(1 if a.before else 0)
