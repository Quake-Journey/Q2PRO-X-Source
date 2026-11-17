#!/usr/bin/env python3
"""Static + behavioural contract for cl_own_blood own-hit visibility."""

import argparse
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
failures = []


parser = argparse.ArgumentParser()
parser.add_argument("--repo", type=Path, default=DEFAULT_ROOT)
args = parser.parse_args()
ROOT = args.repo.resolve()


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


def need(condition, message):
    if not condition:
        failures.append(message)


core_run = subprocess.run(
    [sys.executable, str(ROOT / "tools/check_own_hit_filter_core.py")],
    cwd=ROOT,
    text=True,
    capture_output=True,
)
print(core_run.stdout, end="")
print(core_run.stderr, end="")
need(core_run.returncode == 0, "production own-hit behavioural core is RED")

meson = read("meson.build")
main = read("src/client/main.c")
parse = read("src/client/parse.c")
tent = read("src/client/tent.c")
client_h = read("src/client/client.h")
info = read("src/client/q2prox_cvar_info_q2prox.c")
guided = read("src/client/ui/q2pro-x.menu2")
guided_mp = read("src/client/ui/q2pro-x-mp.menu2")
classic = read("src/client/ui/q2pro-x.menu")
ownership = read("src/common/q2prox_config_ownership.c")

need(meson.count("'src/client/own_hit_filter_core.c',") == 1,
     "production core is not linked exactly once through client_src")
need("CL_OwnHit_ResetState" in main and "CL_OwnHit_ResetState" in client_h,
     "engine adapter reset is missing")
need("CL_OwnHit_BeginMessage" in main and "CL_OwnHit_EndMessage" in main,
     "outer-message adapter boundary is missing")
need("STAT_FLASHES] & 2" in main,
     "ordinary local armor evidence is not sourced from STAT_FLASHES bit 1")
need("pm_type != PM_SPECTATOR" in main
     and "STAT_SPECTATOR] == 0" in main
     and "STAT_CHASE] == 0" in main,
     "spectator/chase frames do not fail visible")
need("q2px_own_hit_filter_frame" in main,
     "accepted player frames do not feed the production core")

need("const bool own_hit_outer = msg_read.data == msg_read_buffer;" in parse,
     "nested zpacket-safe outer-message ownership is missing")
# Q2PRO-X 1.6: the Player Contact transaction shares this exact boundary, so
# both calls now sit inside a braced `own_hit_outer` block.  Assert the
# PROPERTY - every call is outer-only - instead of one literal spelling.  That
# is strictly stronger than the old exact-string test: it also catches a call
# added somewhere else in the function.
_guarded = "".join(re.findall(r"if \(own_hit_outer\)\s*(\{[^{}]*\}|[^;]*;)",
                              parse, re.S))
for _fn in ("CL_OwnHit_BeginMessage();", "CL_OwnHit_EndMessage();"):
    need(parse.count(_fn) > 0, "%s is never called from parse.c" % _fn)
    need(parse.count(_fn) == _guarded.count(_fn),
         "%s is called outside an own_hit_outer guard - a nested zpacket would "
         "then flush the message early" % _fn)
need("CL_OwnHit_FrameUpdate();" in parse,
     "frame evidence is not observed during real server-message parsing")

need("CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_BLOOD" in tent,
     "TE_BLOOD is not routed through the shared typed filter")
need("CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_ARMOR_SPARK" in tent,
     "TE_SPARKS ordinary-armor visual is not routed through the filter")
need("CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_ARMOR_BULLET_SPARK" in tent,
     "TE_BULLET_SPARKS ordinary-armor visual is not routed through the filter")
need("CL_OwnHit_EmitVisual" in tent and "CL_OwnHit_EmitVisual" in main,
     "typed deferred visuals have no single renderer-owned emitter")
need("TE_GUNSHOT never enters the own-hit queue" in tent,
     "explicit TE_GUNSHOT non-filter invariant is missing")
need("AVFX and sound stay outside the deferred visual bundle" in tent,
     "nonvisual side-effect preservation invariant is missing")
need("Q2PX_OWN_HIT_POWER_SCREEN" not in tent
     and "Q2PX_OWN_HIT_POWER_SHIELD" not in tent,
     "power-armor TEs are being filtered without authoritative standard stats")

need("CL_OwnBlood_" not in main + parse + tent + client_h,
     "retired blood-only internal adapter names remain")
need('Cvar_Get("cl_own_blood", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)'
     in main, "cl_own_blood public name/default/scope drifted")
need("cl_own_blood->integer == 0" in main,
     "cl_own_blood 0 no longer means hide local own-hit visuals")
need('"cl_own_blood"' in ownership,
     "config ownership exact-global registry omits cl_own_blood")

info_entry = info[info.find('{ "cl_own_blood"'):]
info_entry = info_entry[:info_entry.find("},") + 2]
need("ordinary armor" in info_entry.lower() and "обычн" in info_entry.lower(),
     "RU/EN cvar-info does not describe ordinary own-armor visuals")
need("enemy" in info_entry.lower() and "противник" in info_entry.lower(),
     "RU/EN cvar-info does not promise enemy impacts remain visible")

for label, text in (("guided", guided), ("generated MP", guided_mp),
                    ("classic", classic)):
    own_rows = [line for line in text.splitlines() if "cl_own_blood" in line]
    need(len(own_rows) == 1, f"{label} menu must have exactly one cl_own_blood row")
    if own_rows:
        row = own_rows[0].lower()
        need("armor" in row and "брон" in row,
             f"{label} menu row does not describe blood + armor")

print(f"OWN HIT VISIBILITY CONTRACT: {len(failures)} failures")
for failure in failures:
    print("RED :", failure)
raise SystemExit(1 if failures else 0)
