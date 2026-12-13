"""Compile the production mod UI core/input and shared font contract.

The graphics tail is excluded from the input fixture at its function boundary;
the decoder, profiles, lifecycle, input and command transport are production C.
Output must be an explicitly assigned bounded test directory.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--build', type=Path, default=ROOT.parent / 'build-win64')
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    commands = json.loads((a.build / 'compile_commands.json').read_text())
    template = next(c for c in commands if c['file'].replace('\\', '/').endswith('/src/client/custom_font.c'))
    flags = shlex.split(template['command'])
    flags.remove('-c')
    i = flags.index('-o')
    del flags[i:i+2]
    old = next(f for f in flags if f.replace('\\', '/').endswith('/src/client/custom_font.c'))
    flags.remove(old)
    owner = (ROOT / 'src/client/mod_ui.c').read_text(encoding='utf-8')
    fixture = (ROOT / 'tests/test_q2prox_mod_ui_input.c').read_text(encoding='utf-8')
    native = a.out / 'mod_ui_input_native.c'
    input_owner = (ROOT / 'src/client/input.c').read_text(encoding='utf-8')
    frame = 'void IN_Frame(void)' + input_owner.split('void IN_Frame(void)', 1)[1].split('\n}', 1)[0] + '\n}\n'
    native.write_text(owner.split('static void menu_text(', 1)[0] + fixture + frame, encoding='utf-8')
    draw = a.out / 'mod_ui_draw_native.c'
    screen = (ROOT / 'src/client/screen.c').read_text(encoding='utf-8')
    scope = screen[screen.index('typedef struct { int width,height;float scale; } modhud_scope_t;'):screen.index('static void SCR_DrawCenterString(void)')]
    scope = 'static struct { int hud_width,hud_height;float hud_scale;int font_pic,sb_pics[2][11]; } scr;\n' + scope
    number = screen[screen.index('static void HUD_DrawNumber('):screen.index('#define DISPLAY_ITEMS')]
    scope += screen[screen.index('static bool picking_scores, picking_pickup;'):screen.index('static void SCR_PickTextLine(', screen.index('void SCR_PickModHud('))]
    scope += '\n#define DIGIT_WIDTH 16\n#define ICON_HEIGHT 24\n#define STAT_MINUS 10\n' + number
    draw.write_text('#define MODUI_DRAW_TEST\n' + owner + fixture + frame + scope +
                    (ROOT / 'tests/test_q2prox_mod_ui_draw.c').read_text(encoding='utf-8'), encoding='utf-8')
    core = ROOT / 'src/common/q2prox_mod_ui.c'
    results = []
    cases = [
        ('decoder', [shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'inc')],
         [ROOT / 'tests/test_q2prox_mod_ui.c', core]),
        ('input', flags + ['-I' + str(ROOT / 'src/client'), '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections'],
         [native, core, ROOT / 'src/shared/shared.c']),
        ('draw', flags + ['-I' + str(ROOT / 'src/client'), '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections'],
         [draw, core, ROOT / 'src/shared/shared.c']),
        ('font', flags + ['-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections'],
         [ROOT / 'tests/test_custom_font.c', ROOT / 'src/shared/shared.c']),
    ]
    for name, options, sources in cases:
        exe = a.out / ('mod_ui_' + name + '.exe')
        compile_result = subprocess.run(options + list(map(str, sources)) + ['-o', str(exe)], cwd=a.build, capture_output=True)
        (a.out / (name + '-compile.log')).write_bytes(compile_result.stdout + compile_result.stderr)
        if compile_result.returncode:
            print(name + ': compile failed; see ' + str(a.out / (name + '-compile.log')))
            return 1
        run = subprocess.run([str(exe)], capture_output=True)
        (a.out / (name + '-run.log')).write_bytes(run.stdout + run.stderr)
        print(run.stdout.decode('utf-8', errors='replace').strip())
        results.append(dict(case=name, result=run.returncode,
                            exe_sha256=hashlib.sha256(exe.read_bytes()).hexdigest()))
        if run.returncode:
            return run.returncode
    (a.out / 'native-results.json').write_text(json.dumps(results, indent=2) + '\n', encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
