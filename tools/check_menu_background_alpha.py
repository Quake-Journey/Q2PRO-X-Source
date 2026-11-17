"""Compile the real menu backdrop/scene gate, optionally proving the old defect."""
import argparse
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--build', type=Path, required=True)
p.add_argument('--out', type=Path, required=True)
p.add_argument('--before', help='Old Git revision for the failing contrast')
a = p.parse_args()
a.out.mkdir(parents=True, exist_ok=True)
entries = json.loads((a.build / 'compile_commands.json').read_text())
entry = next(e for e in entries if e['file'].replace('\\', '/').endswith('/src/client/ui/ui.c'))
tokens = [x or y for x, y in re.findall(r'"([^"]*)"|(\S+)', entry['command'])]
opts = []
it = iter(tokens[1:])
for t in it:
    if t in ('-o', '-MF', '-MQ'): next(it); continue
    if t in ('-MD', '-c') or t.endswith('ui.c'): continue
    opts.append(t)
ui = ROOT / 'src/client/ui/ui.c'
if a.before:
    old_inc = a.out / 'inc/refresh'
    old_inc.mkdir(parents=True, exist_ok=True)
    (old_inc / 'refresh.h').write_bytes(subprocess.check_output(
        ['git', 'show', f'{a.before}:inc/refresh/refresh.h'], cwd=ROOT))
    opts.insert(0, '-I'+str(a.out/'inc'))
    for name in ('ui.c', 'menu.c'):
        data = subprocess.check_output(['git', 'show', f'{a.before}:src/client/ui/{name}'], cwd=ROOT)
        (a.out / name).write_bytes(data)
    ui = a.out / 'ui.c'
    opts += [f'-DMENU_SOURCE="{(a.out / "menu.c").as_posix()}"']
exe = a.out / 'menu_background_alpha.exe'
subprocess.run([tokens[0], *opts, '-flto', '-I'+str(ROOT / 'src/client/ui'), '-ffunction-sections',
                '-fdata-sections', str(ROOT / 'tests/test_menu_background_alpha.c'), str(ui),
                '-Wl,--gc-sections', '-o', str(exe)], cwd=entry['directory'], check=True)
result = subprocess.run([str(exe)], capture_output=True, text=True)
print(result.stdout + result.stderr)
if a.before:
    assert result.returncode == 1, 'Old implementation did not reproduce the defect'
else:
    assert result.returncode == 0, 'Menu opacity regression'
(a.out / 'result.json').write_text(json.dumps(dict(before=a.before, returncode=result.returncode,
    output=result.stdout+result.stderr), indent=2), encoding='utf-8')
