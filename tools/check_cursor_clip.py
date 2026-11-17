"""Compile/run the production cursor boundary against deterministic Win32 faults."""
import argparse
import shutil
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--out', required=True, type=Path)
args = p.parse_args()
args.out.mkdir(parents=True, exist_ok=True)
exe = args.out / 'cursor_clip_test.exe'
subprocess.run([shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-Wno-unused-parameter', str(root / 'tests/test_cursor_clip.c'),
               '-o', str(exe)], check=True)
subprocess.run([str(exe)], check=True)
