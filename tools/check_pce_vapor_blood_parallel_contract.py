#!/usr/bin/env python3
"""Guard the additive Player Contact blood + vaporization contract.

Vaporization is an independent AVFX family.  Enabling it for a weapon must
not suppress that weapon's configured live or corpse blood; zero per-weapon
blood coefficients remain the only way a profile such as Factory BFG opts out
of blood.
"""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
failures: list[str] = []
checks = 0


def need(condition: bool, message: str) -> None:
    global checks
    checks += 1
    if not condition:
        failures.append(message)


def read(relative: str) -> str:
    return (ROOT / relative).read_text(encoding="utf-8")


adapter = read("src/client/avfx_contact.c")
core = read("src/client/avfx_contact_core.c")
header = read("src/client/avfx_contact_core.h")
fixture = read("src/client/avfx_contact_fixture.c")
generator = read("tools/gen_avfx_contact_ui.py")
generated_surfaces = {
    "generator": generator,
    "cvar info": read("src/client/q2prox_cvar_info_contact.inc"),
    "full menu": read("src/client/ui/q2pro-x.menu2"),
    "multiplayer menu": read("src/client/ui/q2pro-x-mp.menu2"),
}

live = re.search(
    r"static void contact_present_decision\([^)]*\)\s*\{(.*?)\n\}",
    adapter,
    re.S,
)
need(live is not None, "live presentation function is present")
if live:
    body = live.group(1)
    vapor = re.search(r"if \(dec->vaporize\)\s*\{(.*?)\}", body, re.S)
    need(vapor is not None, "live hit has a vaporization branch")
    if vapor:
        need("return;" not in vapor.group(1),
             "live vaporization augments the hit instead of returning before blood")
    need(re.search(r"live_coeff\s*<=\s*0\.0f", body) is not None,
         "zero live-blood coefficient suppresses blood independently of vapor")

corpse = re.search(
    r"void CL_AVFX_Contact_PresentRelease\([^)]*\)\s*\{(.*?)\n\}",
    adapter,
    re.S,
)
need(corpse is not None, "corpse release presentation function is present")
if corpse:
    body = corpse.group(1)
    vapor = re.search(r"if \(rel->vaporize\)\s*\{(.*?)\}", body, re.S)
    need(vapor is not None, "corpse release has a vaporization branch")
    if vapor:
        need("return;" not in vapor.group(1),
             "corpse vaporization augments the release instead of returning before blood")

need("t->vaporized ? 0.0f : t->reservoir" not in core,
     "vaporization never zeroes the accumulated corpse-blood reservoir")
need("rel->reservoir = t->reservoir;" in core,
     "corpse release carries its reservoir independently of vaporization")
need("additional visual family" in header,
     "the public decision contract documents vaporization as additive")
need("cf_case_vapor_blood_parallel" in fixture,
     "the shipped runtime fixture covers additive Blaster effects")
need("droplets > d0" in fixture and "stains > s0" in fixture
     and "vapor > v0" in fixture,
     "the runtime fixture requires blood and vapor from the same contact")

for banned in (
    "Replace blood with vaporization",
    "Заменить кровь испарением",
    "0=blood | 1=vaporization",
    "0=кровь | 1=испарение",
    "BFG vaporization instead of blood",
    "испарение от BFG вместо крови",
):
    for surface, text in generated_surfaces.items():
        need(banned not in text,
             f"{surface} no longer advertises mutually exclusive behavior: "
             f"{banned}")

if failures:
    for failure in failures:
        print(f"RED: {failure}")
    print(f"PCE vapor+blood parallel contract: RED ({checks} checks, "
          f"{len(failures)} failures)")
    raise SystemExit(1)

print(f"PCE vapor+blood parallel contract: GREEN ({checks} checks, 0 failures)")
