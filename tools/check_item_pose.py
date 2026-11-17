#!/usr/bin/env python3
"""Check the Item animation pose math (src/refresh/item_pose_math.c).

1. Compiles tests/test_item_pose.c against the production source and runs it:
   full cycles at minimum, default, maximum and 200 random settings, each on a
   grid of model sizes, sampled every 0.5 ms (lift range, positive finite
   scale, continuity, the scale range the cycle promises, the 2-unit envelope
   after the safe amount, volume, clamping of NaN/Inf/out-of-range input).
2. --red compiles scratch copies with known defects (the safe amount ignoring
   the side limit; a landing squash that jumps instead of easing in; a
   deform range that under-reports the squash); the test must fail on each.

usage: check_item_pose.py --out DIR [--red]"""
import argparse
import json
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'src/refresh/item_pose_math.c'
HDR = ROOT / 'inc/refresh/item_pose_math.h'
TEST = ROOT / 'tests/test_item_pose.c'
GCC = 'gcc'

REDS = {
    'side_limit_ignored': ('    if (squash > 0 && radius > 0) {', '    if (0) {'),
    'landing_jump': ('        double in = u < land ? ip_smooth(u / land) : 1;',
                     '        double in = 1; squash = u < land ? p->land_squash : 0;'),
    'range_underreports_squash': ('    float q = p->land_squash + p->wobble;', '    float q = p->land_squash;'),
}


def build_and_run(src_text, out, name):
    d = out / name
    (d / 'inc/refresh').mkdir(parents=True, exist_ok=True)
    (d / 'src/refresh').mkdir(parents=True, exist_ok=True)
    (d / 'tests').mkdir(parents=True, exist_ok=True)
    shutil.copy(HDR, d / 'inc/refresh/item_pose_math.h')
    (d / 'src/refresh/item_pose_math.c').write_text(src_text, encoding='utf-8')
    shutil.copy(TEST, d / 'tests/test_item_pose.c')
    exe = d / 'test_item_pose.exe'
    subprocess.run([GCC, '-std=gnu11', '-O1', '-Wall', '-Wextra', '-I', str(d / 'inc'),
                    str(d / 'tests/test_item_pose.c'), str(d / 'src/refresh/item_pose_math.c'),
                    '-o', str(exe), '-lm'], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    (d / 'output.txt').write_text(r.stdout + r.stderr, encoding='utf-8')
    return r.returncode, r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--red', action='store_true')
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    src = SRC.read_text(encoding='utf-8')
    rc, summary = build_and_run(src, a.out, 'production')
    result = {'production': {'exit': rc, 'summary': summary}}
    ok = rc == 0
    print('production: exit %d %s' % (rc, summary))
    if a.red:
        for name, (old, new) in REDS.items():
            assert src.count(old) == 1, name
            rrc, rsum = build_and_run(src.replace(old, new), a.out, 'red_' + name)
            detected = rrc != 0
            result['red_' + name] = {'exit': rrc, 'summary': rsum, 'detected': detected}
            print('RED %-28s exit %d -> %s' % (name, rrc, 'detected' if detected else 'MISSED'))
            ok = ok and detected
    (a.out / 'result.json').write_text(json.dumps(result, indent=1), encoding='utf-8')
    print('item pose math:', 'GREEN' if ok else 'RED')
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
