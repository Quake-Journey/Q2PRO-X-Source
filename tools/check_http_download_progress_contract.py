#!/usr/bin/env python3
"""Compile and run the engine-free HTTP progress publication contract."""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def compiler() -> str | None:
    for name in ("gcc", "clang", "cc"):
        found = shutil.which(name)
        if found:
            return found
    return None


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--repo",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="repository root",
    )
    parser.add_argument(
        "--controlled-red",
        action="store_true",
        help="mutate terminal success to 0%% and prove the harness catches it",
    )
    args = parser.parse_args()
    repo = args.repo.resolve()
    cc = compiler()
    if not cc:
        print("RED: no C11 compiler found (tried gcc, clang, cc)")
        return 1

    core = repo / "src" / "client" / "http_progress_core.c"
    header = repo / "src" / "client" / "http_progress_core.h"
    harness = repo / "tools" / "http_progress_core_test.c"
    for path in (core, header, harness):
        if not path.is_file():
            print(f"RED: missing contract input: {path}")
            return 1

    with tempfile.TemporaryDirectory(prefix="q2px-http-progress-") as temp_name:
        temp = Path(temp_name)
        compiled_core = core
        if args.controlled_red:
            source = core.read_text(encoding="utf-8")
            needle = "view.percent = 100; /* terminal success */"
            if source.count(needle) != 1:
                print("CONTROLLED RED ERROR: terminal mutation anchor is not unique")
                return 1
            compiled_core = temp / "http_progress_core_mutated.c"
            compiled_core.write_text(
                source.replace(
                    needle,
                    "view.percent = 0; /* controlled RED: lost completion */",
                    1,
                ),
                encoding="utf-8",
            )

        exe = temp / ("http_progress_core_test.exe" if sys.platform == "win32"
                      else "http_progress_core_test")
        command = [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(repo / "src" / "client"),
            str(harness),
            str(compiled_core),
            "-o",
            str(exe),
        ]
        built = subprocess.run(command, text=True, capture_output=True)
        if built.returncode:
            print("RED: HTTP progress core harness did not compile")
            if built.stdout:
                print(built.stdout, end="")
            if built.stderr:
                print(built.stderr, end="")
            return 1

        run = subprocess.run([str(exe)], text=True, capture_output=True)
        if run.stdout:
            print(run.stdout, end="")
        if run.stderr:
            print(run.stderr, end="")

        if args.controlled_red:
            if run.returncode == 0:
                print("CONTROLLED RED FAILURE: harness accepted lost 100%")
                return 1
            print("HTTP progress controlled RED: lost 100% was caught")
            return 0

        return run.returncode


if __name__ == "__main__":
    raise SystemExit(main())
