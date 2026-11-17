#!/usr/bin/env python3
"""Run the maintained Q2PRO-X source/contract checks listed in tools/checks.json.

Each check is a small script (many compile a C test with `gcc` from PATH).
Outputs go below build-checks/ (ignored by Git). Run tools/fetch_dependencies.py
first; checks marked needs_build also need the Meson build directory.

Usage:
  python tools/run_checks.py [--build build-win64] [--jobs 4] [--list] [NAME ...]
"""
import argparse
import concurrent.futures as cf
import json
import os
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
CHECKS = json.loads((ROOT / 'tools' / 'checks.json').read_text(encoding='utf-8'))['checks']


def run(check, build, timeout):
    out = ROOT / 'build-checks' / check['script'].replace('.py', '')
    out.mkdir(parents=True, exist_ok=True)
    args = [a.format(repo=str(ROOT), build=str(build), out=str(out / 'out')) for a in check['args']]
    start = time.time()
    try:
        p = subprocess.run([sys.executable, '-B', str(ROOT / 'tools' / check['script']), *args],
                           cwd=str(ROOT), capture_output=True, timeout=timeout)
        code, log = p.returncode, p.stdout + b'\n--- stderr ---\n' + p.stderr
    except subprocess.TimeoutExpired as e:
        code, log = 'timeout', (e.stdout or b'') + (e.stderr or b'')
    (out / 'log.txt').write_bytes(log)
    return check['script'], code, time.time() - start, out / 'log.txt'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('names', nargs='*')
    ap.add_argument('--build', default='build-win64')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 4))
    ap.add_argument('--timeout', type=int, default=900)
    ap.add_argument('--list', action='store_true')
    a = ap.parse_args()
    if a.list:
        for c in CHECKS:
            print(f"{c['script']:60s} {'[build] ' if c.get('needs_build') else ''}{c['purpose']}")
        return
    build = (ROOT / a.build) if not Path(a.build).is_absolute() else Path(a.build)
    selected = [c for c in CHECKS if not a.names or c['script'] in a.names]
    skipped = [c['script'] for c in selected if c.get('needs_build') and not (build / 'build.ninja').exists()]
    selected = [c for c in selected if c['script'] not in skipped]
    failed = []
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        for script, code, secs, log in ex.map(lambda c: run(c, build, a.timeout), selected):
            print(f"{'PASS' if code == 0 else 'FAIL'} {script} ({secs:.1f}s)", flush=True)
            if code != 0:
                failed.append((script, log))
    for script in skipped:
        print(f'SKIP {script} (needs the build directory {build})')
    print(f'{len(selected) - len(failed)} passed, {len(failed)} failed, {len(skipped)} skipped')
    for script, log in failed:
        print(f'  log: {log}')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
