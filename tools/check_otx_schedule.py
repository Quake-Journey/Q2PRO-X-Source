"""Check of the OpenTDM-X updater schedule (src/client/otx_schedule.c).

Compiles tests/test_otx_schedule.c with the production module (no client
code, no I/O) and runs it: window edges, all-day and overnight windows,
weekdays, every-N-days intervals, year and leap-day edges, jitter bounds.

Usage: python tools/check_otx_schedule.py --out NEWDIR [--cc GCC]
"""
import argparse
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--cc', default=shutil.which('gcc'))
    a = ap.parse_args()
    if a.out.exists():
        raise SystemExit('use a new output directory')
    a.out.mkdir(parents=True)
    exe = a.out / 'test_otx_schedule.exe'
    subprocess.run([a.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', str(ROOT / 'tests/test_otx_schedule.c'),
                    str(ROOT / 'src/client/otx_schedule.c'), '-o', str(exe)], check=True, creationflags=NO_WINDOW)
    run = subprocess.run([str(exe)], capture_output=True, text=True, creationflags=NO_WINDOW)
    (a.out / 'output.txt').write_text(run.stdout + run.stderr, encoding='utf-8')
    print(run.stdout, end='')
    raise SystemExit(run.returncode)


if __name__ == '__main__':
    main()
