#!/usr/bin/env python3
"""Compile and run the production own-hit filter core behavioural test."""

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build-checks" / "own-hit-filter"
EXE = OUT / "own_hit_filter_core_test.exe"

OUT.mkdir(parents=True, exist_ok=True)
cc = shutil.which("gcc")
if not cc:
    print("OWN HIT FILTER: RED - gcc is unavailable")
    raise SystemExit(1)

cmd = [
    cc,
    "-std=c11",
    "-O1",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-I",
    str(ROOT / "src/client"),
    str(ROOT / "tools/own_hit_filter_core_test.c"),
    str(ROOT / "src/client/own_hit_filter_core.c"),
    "-o",
    str(EXE),
]
compiled = subprocess.run(cmd, text=True, capture_output=True)
if compiled.returncode:
    print("OWN HIT FILTER: RED - production core did not compile")
    print(compiled.stdout, end="")
    print(compiled.stderr, end="")
    raise SystemExit(1)

run = subprocess.run([str(EXE)], text=True, capture_output=True)
print(run.stdout, end="")
print(run.stderr, end="")
raise SystemExit(run.returncode)
