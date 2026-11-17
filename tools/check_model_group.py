#!/usr/bin/env python3
"""Check the gl_modulate_group_* pose registry (src/client/model_group_registry.h).

1. Compiles and runs tests/test_model_group.c against the production header.
2. Oracle: re-derives every monster death interval from src/game/m_*.c/.h (a
   move is a death move when its name says "death" or it ends in a *_dead
   think) and requires the header table to equal it, model by model.  Static
   dead bodies come from g_misc.c.  m_actor.c is excluded on purpose: its frame
   table (481 frames) does not describe players/male/tris.md2 (198 frames), so
   it has no reliable pose semantics.
3. --red re-introduces known wrong classifications into a scratch copy of the
   header; the test must fail on every one.

usage: check_model_group.py --out DIR [--red]
"""
import argparse
import json
import re
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'src/client/model_group_registry.h'
TEST = ROOT / 'tests/test_model_group.c'
EXCLUDED = {'m_actor.c': 'frame table does not describe players/male/tris.md2'}


def derive():
    game = ROOT / 'src/game'
    table = {}
    for c in sorted(game.glob('m_*.c')):
        text = c.read_text(encoding='utf-8', errors='replace')
        frames = {}
        for inc in re.findall(r'#include\s+"(m_\w+\.h)"', text):
            if (game / inc).exists():
                frames.update({n: int(v) for n, v in re.findall(
                    r'#define\s+(FRAME_\w+)\s+(\d+)', (game / inc).read_text(errors='replace'))})
        primary = re.findall(r's\.modelindex\s*=\s*gi\.modelindex\("(models/monsters/[^"]+)"\)', text)
        primary += re.findall(r'->model\s*=\s*"(models/monsters/[^"]+)"', text)
        if c.name in EXCLUDED or not frames or not primary:
            continue
        assert len(set(primary)) == 1, (c.name, primary)
        deaths = []
        for m in re.finditer(r'mmove_t\s+(\w+)\s*=\s*\{\s*(FRAME_\w+)\s*,\s*(FRAME_\w+)\s*,\s*\w+\s*,\s*(\w+)\s*\}', text):
            name, a, b, end = m.groups()
            if 'death' in name or end.endswith('_dead'):
                deaths.append([min(frames[a], frames[b]), max(frames[a], frames[b])])
        table.setdefault(primary[0], []).extend(deaths)
    misc = (ROOT / 'src/game/g_misc.c').read_text(encoding='utf-8', errors='replace')
    props = set()
    for fn, model in (('SP_misc_deadsoldier', 'models/deadbods/dude/tris.md2'),
                      ('SP_monster_commander_body', 'models/monsters/commandr/tris.md2')):
        body = misc.split('void ' + fn + '(', 1)[1].split('\n}', 1)[0]
        assert model in body, (fn, model)
        props.add(model)
    return {k: sorted(v) for k, v in table.items()}, props


def build_and_run(header_dir, out, name):
    exe = out / (name + '.exe')
    src = out / (name + '.c')
    text = TEST.read_text(encoding='utf-8').replace('../src/client/model_group_registry.h',
                                                    (header_dir / 'model_group_registry.h').as_posix())
    src.write_text(text, encoding='utf-8')
    subprocess.run([shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)],
                   check=True)
    return exe


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--red', action='store_true')
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    exe = build_and_run(HEADER.parent, args.out, 'model_group_test')
    print(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.strip())
    dump = json.loads(subprocess.run([str(exe), '--dump'], check=True, capture_output=True, text=True).stdout)

    derived, props = derive()
    header = {a['path']: sorted(a['deaths']) for a in dump['actors'] if not a['dead_prop']}
    header_props = {a['path'] for a in dump['actors'] if a['dead_prop']}
    errors = []
    for model in sorted(set(derived) | set(header)):
        if derived.get(model) != header.get(model):
            errors.append(f'{model}: game source {derived.get(model)} != registry {header.get(model)}')
    if props != header_props:
        errors.append(f'dead props: g_misc.c {sorted(props)} != registry {sorted(header_props)}')
    m_player = (ROOT / 'src/game/m_player.h').read_text()
    first = int(re.search(r'#define FRAME_crdeath1\s+(\d+)', m_player).group(1))
    last = int(re.search(r'#define FRAME_death308\s+(\d+)', m_player).group(1))
    if dump['player'] != [first, last]:
        errors.append(f'player deaths {dump["player"]} != m_player.h {first}..{last}')
    result = dict(models=len(header), dead_props=sorted(header_props), player=dump['player'],
                  excluded=EXCLUDED, errors=errors)
    (args.out / 'model_group_result.json').write_text(json.dumps(result, indent=2), encoding='utf-8')
    for e in errors:
        print('FAIL', e)
    if errors:
        raise SystemExit(1)
    print(f'Model group oracle: {len(header)} monster models and {len(header_props)} static bodies '
          f'match src/game exactly; player {first}..{last}')

    if args.red:
        hdr = HEADER.read_text(encoding='utf-8')
        mutants = {
            'insane flattened to one min..max span': (
                '{ { 210, 226 }, { 245, 251 } }', '{ { 210, 251 } }'),
            'insane taken from the old AVFX inventory (55..116 are stand frames)': (
                '{ { 210, 226 }, { 245, 251 } }', '{ { 55, 116 } }'),
            'crouched player death missed (178..197 only)': (
                '#define MG_PLAYER_DEATH_FIRST   173', '#define MG_PLAYER_DEATH_FIRST   178'),
            'case-sensitive model match': (
                "char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;", 'char cb = *b;'),
        }
        caught = 0
        for i, (name, (good, bad)) in enumerate(mutants.items(), 1):
            assert hdr.count(good) == 1, name
            d = args.out / f'red_{i}'
            d.mkdir(exist_ok=True)
            (d / 'model_group_registry.h').write_text(hdr.replace(good, bad), encoding='utf-8')
            rexe = build_and_run(d, d, 'red')
            r = subprocess.run([str(rexe)], capture_output=True, text=True, timeout=60)
            ok = r.returncode != 0
            caught += ok
            print(f"RED {'detected' if ok else 'MISSED'}: {name}")
        print(f'Model group RED: {caught}/{len(mutants)} detected')
        if caught != len(mutants):
            raise SystemExit(1)


if __name__ == '__main__':
    main()
