#!/usr/bin/env python3
"""Guard Surface Materials against derivatives in divergent GLSL control flow."""

import argparse
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
SHADER = ROOT / "src" / "refresh" / "shader.c"


def fail(message: str) -> None:
    print(f"FAIL: {message}")
    raise SystemExit(1)


parser = argparse.ArgumentParser()
parser.add_argument("--source", type=Path, default=SHADER)
args = parser.parse_args()
text = args.source.read_text(encoding="utf-8")
start = text.find("/* One family is by far the common case.")
end = text.find("if (bits & GLS_AVFX_PARTICLE_SHAPES)", start)
if start < 0 or end <= start:
    fail("Surface Materials fragment block delimiters are present")

block = text[start:end]
gate = block.find("if (((Q2PX_SM_HAS_MOLD")
if gate < 0:
    fail("Surface Materials runtime face/family gate is present")

preamble = block[:gate]
divergent = block[gate:]
calls = re.compile(r"\b(?:dFdx|dFdy|fwidth)\s*\(")


def without_comments(source: str) -> str:
    return re.sub(
        r"/\*.*?\*/",
        lambda match: "\n" * match.group(0).count("\n"),
        source,
        flags=re.S,
    )


preamble_code = without_comments(preamble)
divergent_code = without_comments(divergent)

if len(calls.findall(preamble_code)) != 2:
    fail("exactly dFdx(v_world_pos) and dFdy(v_world_pos) run before the runtime gate")
if "dFdx(v_world_pos)" not in preamble or "dFdy(v_world_pos)" not in preamble:
    fail("world-position derivatives are computed before the runtime gate")
unsafe = calls.search(divergent_code)
if unsafe:
    line = text[: start + gate + unsafe.start()].count("\n") + 1
    fail(f"derivative instruction remains in divergent Surface Materials flow at shader.c:{line}")
if re.search(r"\bsm_tex3\s*\(", divergent_code):
    fail("implicit derivative helper sm_tex3 is called from divergent Surface Materials flow")

required = (
    "vec2(dot(q2px_sm_dwdx, bk_h), dot(q2px_sm_dwdx, bk_v))",
    "vec2 bpdx0 = q2px_sm_dwdx.yz / bk_dwp",
    "vec2 bdx0 = q2px_sm_dwdx.yz / bk_dw",
    "vec2 cdx0 = q2px_sm_dwdx.yz / cr_dw",
    "vec2 ww_dx0 = q2px_sm_dwdx.yz / ww_dw",
    "vec2 sm_dx0 = q2px_sm_dwdx.yz / sm_dw",
    "vec2 gr_dx0 = q2px_sm_dwdx.yz / gr_dw",
    "vec2(dot(q2px_sm_dwdx, cw_hax), dot(q2px_sm_dwdx, cw_vax))",
    "vec2(dot(q2px_sm_dwdx, dr_t), dot(q2px_sm_dwdx, dr_b))",
)
normalized = " ".join(divergent.split())
missing = [needle for needle in required if needle not in normalized]
if missing:
    fail("families do not all derive gradients from the uniform-flow world gradient: "
         + ", ".join(missing))

print("PASS: Surface Materials derivatives stay before divergent runtime control flow")
sys.exit(0)
