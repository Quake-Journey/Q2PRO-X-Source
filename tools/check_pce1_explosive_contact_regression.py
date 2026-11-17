#!/usr/bin/env python3
"""Tight PCE-1 regression for the PO's explosive-contact report.

This guard stays deliberately narrow.  It checks the production call sites
which caused three visible symptoms at once: position-only explosion packets
inheriting another temp entity's direction, decorative persistent bullet holes
being authored around blast decals, and the explosive resolver consuming the
only fire context before same-message monster blood can use it.
"""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
PARSE = (ROOT / "src/client/parse.c").read_text(encoding="utf-8")
TENT = (ROOT / "src/client/tent.c").read_text(encoding="utf-8")
CONTACT = (ROOT / "src/client/avfx_contact.c").read_text(encoding="utf-8")
FIXTURE = (ROOT / "src/client/avfx_contact_fixture.c").read_text(encoding="utf-8")
REFRESH = (ROOT / "src/refresh/avfx_contact.c").read_text(encoding="utf-8")

checks = 0
failures = []


def check(ok: bool, message: str) -> None:
    global checks
    checks += 1
    print(("GREEN  " if ok else "RED    ") + message)
    if not ok:
        failures.append(message)


def between(text: str, start: str, end: str) -> str:
    a = text.index(start)
    b = text.index(end, a + len(start))
    return text[a:b]


packet = between(PARSE, "static void CL_ParseTEntPacket(void)",
                 "static void CL_ParseMuzzleFlashPacket(int mask)")
reset = re.search(r"memset\s*\(\s*&te\s*,\s*0\s*,\s*sizeof\s*\(\s*te\s*\)\s*\)",
                  packet)
read_type = packet.find("MSG_ReadByte()")
check(bool(reset) and reset.start() > read_type,
      "every temp entity clears stale fields immediately after reading its type")

resolver = between(TENT, "static weapon_sound_group_t CL_ResolveLocalExplosiveImpact(",
                   "static bool CL_ResolveLocalImpactPath(")
check("best->active = false" not in resolver,
      "an explosion does not erase the fire context needed by same-message blood")
check("best->explosive_claimed = true" in resolver,
      "the explosive resolver still records its exactly-once claim")
check("ctx->explosive_claimed" in resolver,
      "a claimed context cannot authorize a second explosion")

spawn = between(CONTACT, "static void contact_spawn_decal(",
                "/* ------------------------------------------------------------------ */\n/* Decision presentation.")
check("c->style = R_AVFX_CONTACT_DECAL_PUNCTURE" not in spawn,
      "rocket/grenade/BFG do not manufacture persistent bullet holes")

check("case 8:  return R_AVFX_CONTACT_DECAL_SCORCH" in REFRESH,
      "rocket keeps its dedicated crater style")
check("case 11: return R_AVFX_CONTACT_DECAL_ENERGY_SCORCH" in REFRESH,
      "BFG keeps its dedicated energy-crater style")

size_function = re.search(
    r"float\s+R_AvfxContact_DecalBaseSize\s*\([^)]*\)\s*\{(.*?)\n\}",
    REFRESH, re.DOTALL)
base_sizes = []
if size_function:
    size_array = re.search(
        r"static\s+const\s+float\s+sizes\s*\[[^]]+\]\s*=\s*\{(.*?)\};",
        size_function.group(1), re.DOTALL)
    if size_array:
        for line in size_array.group(1).splitlines():
            code = line.split("/*", 1)[0]
            value = re.search(r"([-+]?(?:\d+(?:\.\d*)?|\.\d+))f\b", code)
            if value:
                base_sizes.append(float(value.group(1)))
size_hierarchy = (len(base_sizes) >= 9
                  and base_sizes[6] < base_sizes[7] < base_sizes[8]
                  and abs(base_sizes[8] - 104.0) < 1e-6
                  and base_sizes[8] == max(base_sizes))
check(size_hierarchy,
      "the parsed crater base sizes keep grenade < rocket < BFG and BFG=104")

check("s.mean_extent >= s.min_extent" in FIXTURE
      and "(s.max_extent - s.min_extent) * 0.20f" in FIXTURE
      and "s.mean_extent >= s.main_size * 0.55f" not in FIXTURE,
      "runtime crater-area proof respects BSP edge clipping instead of "
      "requiring an unbounded BFG disk")

print(f"PCE EXPLOSIVE CONTACT REGRESSION: {checks} checks, "
      f"{len(failures)} failures")
if failures:
    print("PCE EXPLOSIVE CONTACT REGRESSION: RED")
    sys.exit(1)
print("PCE EXPLOSIVE CONTACT REGRESSION: GREEN")
