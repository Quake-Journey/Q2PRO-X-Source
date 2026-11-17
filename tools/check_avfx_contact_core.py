#!/usr/bin/env python3
"""Compile and run the production Player Contact Effects core behavioural test.

Q2PRO-X 1.6 PCE-1.  The test links the SHIPPED translation unit
src/client/avfx_contact_core.c, so a green result is a statement about
production code, not about a re-implementation of it.
"""

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build-checks" / "contact-core"
EXE = OUT / "avfx_contact_core_test.exe"

OUT.mkdir(parents=True, exist_ok=True)
cc = shutil.which("gcc")
if not cc:
    print("AVFX CONTACT CORE: RED - gcc is unavailable")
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
    str(ROOT / "tools/avfx_contact_core_test.c"),
    str(ROOT / "src/client/avfx_contact_core.c"),
    # The actor material registry is engine-free too; the test proves the
    # SHIPPED table (dispatch 2026-08-28 E), not a copy of it.
    str(ROOT / "src/client/avfx_contact_material.c"),
    "-lm",
    "-o",
    str(EXE),
]
compiled = subprocess.run(cmd, text=True, capture_output=True)
if compiled.returncode:
    print("AVFX CONTACT CORE: RED - production core did not compile")
    print(compiled.stdout, end="")
    print(compiled.stderr, end="")
    raise SystemExit(1)

run = subprocess.run([str(EXE)], text=True, capture_output=True)
print(run.stdout, end="")
print(run.stderr, end="")
raise SystemExit(run.returncode)
