"""Native palette/effects contract plus named-menu coverage and syntax."""
import argparse,json,re,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser();p.add_argument('--build',type=Path,required=True);p.add_argument('--out',type=Path,required=True)
a=p.parse_args();a.out.mkdir(parents=True,exist_ok=True)
entries=json.loads((a.build/'compile_commands.json').read_text())
e=next(e for e in entries if e['file'].replace('\\','/').endswith('/src/client/ui/ui.c'))
tokens=[x or y for x,y in re.findall(r'"([^"]*)"|(\S+)',e['command'])];opts=[];it=iter(tokens[1:])
for t in it:
    if t in ('-o','-MF','-MQ'):next(it);continue
    if t in ('-MD','-c') or t.endswith('ui.c'):continue
    opts.append(t)
for rel in ['src/client/avfx_surface_drawing.c','src/client/avfx_surface_volumes.c','src/client/modhelp.c','src/client/menu_colors.c','src/client/appearance_preset.c','src/client/ui/script.c','src/client/ui/avfx_preset_confirm.c','src/client/ui/modcfg_presets.c','src/client/ui/network_god_confirm.c','src/client/ui/mapgen_notice.c','src/client/ui/player_appearance.c','src/client/ui/vis_player_models.c','src/refresh/world_style.c','src/client/music_visualizer.c','src/client/console.c','src/client/screen.c','src/client/ui/menu.c','src/client/ui/q2prox_music_buttons.c']:
    subprocess.run([tokens[0],*opts,'-fsyntax-only',str(ROOT/rel)],cwd=e['directory'],check=True)
exe=a.out/'menu_colors.exe'
subprocess.run([tokens[0],*opts,'-ffunction-sections','-fdata-sections',str(ROOT/'tests/test_menu_colors.c'),str(ROOT/'src/shared/shared.c'),'-Wl,--gc-sections','-o',str(exe)],cwd=e['directory'],check=True)
result=subprocess.run([str(exe)],capture_output=True,text=True);print(result.stdout+result.stderr);assert result.returncode==0
source=(ROOT/'src/client/menu_colors.c').read_text();names=set(re.findall(r'Cvar_Get\("([^"]+)"',source))
help=(ROOT/'src/client/q2prox_cvar_info_q2prox.c').read_text(encoding='utf8');ownership=(ROOT/'src/common/q2prox_config_ownership.c').read_text()
for name in names:assert f'"{name}"' in help and f'"{name}"' in ownership,name
for name in ['q2pro-x.menu2','q2pro-x-mp.menu2']:
    menu=(ROOT/'src/client/ui'/name).read_text(encoding='utf8')
    for cv in names:
        rows=[l for l in menu.splitlines() if re.search(r'\b'+cv+r'\b',l) and l.lstrip().startswith(('pairs ','range ','toggle '))]
        assert rows and any('--live' in row for row in rows),cv
    assert all(len(line.encode())<1024 for line in menu.splitlines())
    assert '--palette' in menu and 'Огненно-красный' in (ROOT/'inc/shared/named_colors.inc').read_text(encoding='utf8')
preset_exe=a.out/'appearance_presets.exe'
subprocess.run([tokens[0],*opts,'-ffunction-sections','-fdata-sections',str(ROOT/'tests/test_appearance_presets.c'),str(ROOT/'src/shared/shared.c'),'-Wl,--gc-sections','-o',str(preset_exe)],cwd=e['directory'],check=True)
storage=a.out/'storage';storage.mkdir(exist_ok=True)
# Each fixture owns only these six filenames within its private output folder.
for p in storage.glob('user_*.dat*'):p.unlink()
preset_result=subprocess.run([str(preset_exe)],cwd=storage,capture_output=True,text=True)
print(preset_result.stdout+preset_result.stderr);assert preset_result.returncode==0
assert len(list(storage.glob('user_*.dat')))==6, 'Snapshots must be inside the private test directory'
reload_result=subprocess.run([str(preset_exe),'--reload'],cwd=storage,capture_output=True,text=True)
print(reload_result.stdout+reload_result.stderr);assert reload_result.returncode==0
(a.out/'result.json').write_text(json.dumps({'status':'PASS','global_cvars':len(names),'native':result.stdout,'presets':preset_result.stdout,'restart':reload_result.stdout,'menu_max_bytes':max(len(l.encode()) for l in menu.splitlines())},ensure_ascii=False,indent=2),encoding='utf8')
