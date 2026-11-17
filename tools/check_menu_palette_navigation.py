"""Exercise production palette controls; --before proves the original failure."""
import argparse
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--build', type=Path, required=True)
p.add_argument('--out', type=Path, required=True)
p.add_argument('--before')
a = p.parse_args()
a.out.mkdir(parents=True, exist_ok=True)
entries = json.loads((a.build/'compile_commands.json').read_text())
entry = next(e for e in entries if e['file'].replace('\\','/').endswith('/src/client/ui/ui.c'))
tokens = [x or y for x,y in re.findall(r'"([^"]*)"|(\S+)',entry['command'])]
opts=[]
it=iter(tokens[1:])
for t in it:
    if t in ('-o','-MF','-MQ'): next(it); continue
    if t in ('-MD','-c') or t.endswith('ui.c'): continue
    opts.append(t)
if a.before:
    old=a.out/'menu.c'
    old.write_bytes(subprocess.check_output(['git','show',f'{a.before}:src/client/ui/menu.c'],cwd=ROOT))
    opts += [f'-DMENU_SOURCE="{old.as_posix()}"','-DPALETTE_NAVIGATION_BASELINE']
exe=a.out/'menu_palette_navigation.exe'
subprocess.run([tokens[0],*opts,'-flto','-I'+str(ROOT/'src/client/ui'),'-ffunction-sections',
    '-fdata-sections',str(ROOT/'tests/test_menu_palette_navigation.c'),str(ROOT/'src/shared/shared.c'),
    '-Wl,--gc-sections','-o',str(exe)],cwd=entry['directory'],check=True)
r=subprocess.run([str(exe)],capture_output=True,text=True)
print(r.stdout+r.stderr)
(a.out/'result.json').write_text(json.dumps(dict(before=a.before,returncode=r.returncode,output=r.stdout+r.stderr),indent=2),encoding='utf-8')
assert r.returncode==(1 if a.before else 0)
