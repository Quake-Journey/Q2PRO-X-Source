"""Compile/run the production mouse bookkeeping (src/windows/mouse_input.h) against deterministic Win32 faults.

--red additionally re-introduces each pre-fix defect into a scratch copy of the
header and requires the same test to FAIL on every one of them.
"""
import argparse
import shutil
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--out', required=True, type=Path)
p.add_argument('--red', action='store_true', help='prove the test detects the old defects')
args = p.parse_args()
args.out.mkdir(parents=True, exist_ok=True)
exe = args.out / 'mouse_input_test.exe'
subprocess.run([shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
               '-Wno-unused-parameter', str(root / 'tests/test_mouse_input.c'),
               '-o', str(exe)], check=True)
subprocess.run([str(exe)], check=True)

# Each pair: (fixed code, the pre-fix behaviour it replaced).
MUTANTS = {
    'turn-off ignores a refused SPI_SETMOUSE': (
        "    if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, zero, 0))\n"
        "        return win_mouse_accel_fail_(st, &st->apply_failures, now, false,\n"
        "                                     WIN_ACCEL_EV_APPLY_FAILED);\n",
        "    WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, zero, 0);\n"),
    'give-back drops the obligation on failure': (
        "        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, st->saved, 0))\n"
        "            return win_mouse_accel_fail_(st, &st->restore_failures, now, true,\n"
        "                                         WIN_ACCEL_EV_RESTORE_FAILED);\n",
        "        WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, st->saved, 0);\n"),
    'refused recentre treated as done': (
        "    if (*warped == WIN_WARP_FAILED) {\n        st->ref = cp;\n    }\n",
        "    if (*warped == WIN_WARP_FAILED) {\n        st->ref = centre;\n    }\n"),
    'delta measured from the centre, not the real position': (
        "    *dx = cp.x - st->ref.x;\n    *dy = cp.y - st->ref.y;\n",
        "    *dx = cp.x - centre.x;\n    *dy = cp.y - centre.y;\n"),
    'give-back overwrites a newer setting from another program': (
        "    return owed ? WIN_ACCEL_OS_OWED : ours ? WIN_ACCEL_OS_OURS : WIN_ACCEL_OS_EXTERNAL;\n",
        "    return owed ? WIN_ACCEL_OS_OWED : WIN_ACCEL_OS_OURS;\n"),
    'unreadable state at release written blindly': (
        "            if (!force)\n",
        "            if (false)\n"),
    'readback after the recentre absorbs real movement': (
        "        st->warp_moved++;\n        st->ref = anchor;\n",
        "        st->warp_moved++;\n        st->ref = actual;\n"),
    'target on no monitor treated as reachable': (
        "    reachable = WIN_MOUSE_OS(MonitorFromPoint)(anchor, MONITOR_DEFAULTTONULL) != NULL;\n",
        "    reachable = true;\n"),
    'equal read-backs adopted as confinement (round-2 rule)': (
        "        st->warp_moved++;\n        st->ref = anchor;\n",
        "        static POINT prev;\n        static bool have;\n"
        "        bool again = have && prev.x == actual.x && prev.y == actual.y;\n"
        "        prev = actual;\n        have = true;\n"
        "        st->warp_moved++;\n        st->ref = again ? actual : anchor;\n"),
    'cursor clip ignored when placing': (
        "    if (WIN_MOUSE_OS(GetClipCursor)(&clip) &&\n",
        "    if (false && WIN_MOUSE_OS(GetClipCursor)(&clip) &&\n"),
}

if args.red:
    hdr = (root / 'src/windows/mouse_input.h').read_text(encoding='utf-8')
    test = (root / 'tests/test_mouse_input.c').read_text(encoding='utf-8')
    detected = 0
    for i, (name, (fixed, old)) in enumerate(MUTANTS.items(), 1):
        if hdr.count(fixed) != 1:
            raise SystemExit(f'mutant anchor missing or ambiguous: {name}')
        d = args.out / f'red_{i}'
        (d / 'src/windows').mkdir(parents=True, exist_ok=True)
        (d / 'tests').mkdir(parents=True, exist_ok=True)
        (d / 'src/windows/mouse_input.h').write_text(hdr.replace(fixed, old), encoding='utf-8')
        (d / 'tests/test_mouse_input.c').write_text(test, encoding='utf-8')
        mexe = d / 'red.exe'
        subprocess.run([shutil.which('gcc'), '-std=c11', '-Wall', '-Wextra',
                        '-Wno-unused-parameter', '-Wno-unused-variable',
                        str(d / 'tests/test_mouse_input.c'), '-o', str(mexe)], check=True)
        r = subprocess.run([str(mexe)], capture_output=True, text=True, timeout=60)
        ok = r.returncode != 0
        detected += ok
        print(f"RED {'detected' if ok else 'MISSED'}: {name}")
    print(f'Mouse input RED: {detected}/{len(MUTANTS)} pre-fix defects detected')
    if detected != len(MUTANTS):
        raise SystemExit(1)
