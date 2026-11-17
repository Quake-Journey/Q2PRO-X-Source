#!/usr/bin/env python3
"""Regression guard for Q2PRO-X managed cfg execution capacity.

It mirrors COM_Compress closely enough to measure the exact byte count which
Cmd_ExecuteFileInto compares with CMD_BUFFER_SIZE, then optionally checks every
live cfg in the three supported mod roots.  The source contract requires at
least 512 KiB even without a live Release tree, so the old 64 KiB ceiling
cannot return on another developer machine.
"""

from __future__ import annotations

import argparse
import ast
import operator
import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MIN_CFG_CAPACITY = 512 * 1024


def eval_int_expr(text: str) -> int:
    ops = {
        ast.LShift: operator.lshift,
        ast.RShift: operator.rshift,
        ast.Add: operator.add,
        ast.Sub: operator.sub,
        ast.Mult: operator.mul,
        ast.FloorDiv: operator.floordiv,
        ast.BitOr: operator.or_,
    }

    def walk(node: ast.AST) -> int:
        if isinstance(node, ast.Expression):
            return walk(node.body)
        if isinstance(node, ast.Constant) and isinstance(node.value, int):
            return node.value
        if isinstance(node, ast.BinOp) and type(node.op) in ops:
            return ops[type(node.op)](walk(node.left), walk(node.right))
        raise ValueError(f"unsupported integer expression: {text}")

    return walk(ast.parse(text, mode="eval"))


def command_buffer_size() -> int:
    header = (ROOT / "inc/common/cmd.h").read_text(encoding="utf-8")
    match = re.search(r"^#define\s+CMD_BUFFER_SIZE\s+(.+?)(?:\s*//.*)?$",
                      header, re.MULTILINE)
    if not match:
        raise RuntimeError("CMD_BUFFER_SIZE is missing")
    return eval_int_expr(match.group(1).strip())


def com_compress_size(data: bytes) -> int:
    """Byte-for-byte length model of src/shared/shared.c COM_Compress."""
    data = data + b"\0\0\0"
    s = 0
    out = bytearray()
    pending = 0
    while data[s]:
        if data[s] <= 32:
            if pending == 0:
                pending = 32
            while data[s] <= 32:
                c = data[s]
                s += 1
                if c == 10:
                    pending = 10
                if c == 0:
                    return len(out)
        if data[s] == 47 and data[s + 1] == 47:
            pending = 32
            s += 2
            while data[s] and data[s] != 10:
                s += 1
            continue
        if data[s] == 47 and data[s + 1] == 42:
            pending = 32
            s += 2
            while data[s]:
                if data[s] == 42 and data[s + 1] == 47:
                    s += 2
                    break
                if data[s] == 10:
                    pending = 10
                s += 1
            continue
        if pending:
            out.append(pending)
            pending = 0
        if data[s] == 34:
            s += 1
            out.append(34)
            while True:
                c = data[s]
                s += 1
                if c == 0:
                    return len(out)
                out.append(c)
                if c == 34:
                    break
            continue
        if data[s] == 92 and data[s + 1] == 10:
            s += 2
            continue
        if data[s] == 92 and data[s + 1] == 13 and data[s + 2] == 10:
            s += 3
            continue
        while data[s] > 32:
            out.append(data[s])
            s += 1
    return len(out)


def managed_files(release: Path) -> list[Path]:
    result = []
    for mod in ("baseq2", "opentdm", "openffa"):
        folder = release / mod / "q2pro-x"
        if folder.is_dir():
            result.extend(sorted(folder.rglob("*.cfg")))
        # Player-supplied mod cfgs (for example opentdm/duel.cfg) use the
        # exact same Cmd_ExecuteFileInto path and must fit the same contract.
        mod_root = release / mod
        if mod_root.is_dir():
            result.extend(sorted(p for p in mod_root.glob("*.cfg")
                                 if p not in result))
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--release", type=Path,
                        help="optional live Release tree to audit")
    args = parser.parse_args()

    limit = command_buffer_size()
    failures = []
    if limit < MIN_CFG_CAPACITY:
        failures.append(
            f"CMD_BUFFER_SIZE must be at least {MIN_CFG_CAPACITY}, got {limit}")
    # A generated managed config is already above 64 KiB in the PO tree.
    # Keep ample deterministic headroom instead of fixing only today's byte.
    synthetic = (b'set q2prox_capacity_probe "0123456789abcdef"\n' * 3000)
    synthetic_size = com_compress_size(synthetic)
    if synthetic_size >= limit:
        failures.append(
            f"synthetic managed cfg compresses to {synthetic_size} bytes, "
            f"but CMD_BUFFER_SIZE is only {limit}")

    if args.release:
        files = managed_files(args.release)
        if not files:
            failures.append(f"no cfg fixtures found under {args.release}")
        measured = []
        for path in files:
            size = com_compress_size(path.read_bytes())
            measured.append((size, path))
            if size >= limit:
                failures.append(
                    f"{path} reproduces 'File too large': {size} >= {limit}")
        measured.sort(reverse=True)
        print(f"audited {len(measured)} live cfg files under {args.release}")
        for size, path in measured[:15]:
            print(f"{path}: compressed={size}, limit={limit}")

    if failures:
        for failure in failures:
            print("FAIL:", failure)
        print(f"Q2PRO-X managed cfg exec capacity: RED ({len(failures)} failures)")
        return 1
    print("Q2PRO-X managed cfg exec capacity: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
