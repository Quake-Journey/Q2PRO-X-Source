#!/usr/bin/env python3
"""Guard that AVFX water splashes never reuse Quake II's blood palette."""

from __future__ import annotations

import argparse
import re
from pathlib import Path


DEFAULT_ROOT = Path(__file__).resolve().parents[1]
WATER_COLOR = "AVFX_PARTICLE_COLOR_BLUE_WATER"


def read(root: Path, rel: str) -> str:
    return (root / rel).read_text(encoding="utf-8", errors="replace")


def need(failures: list[str], condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def check_sources(sources: dict[str, str]) -> list[str]:
    failures: list[str] = []
    avfx = sources["avfx"]
    tent = sources["tent"]
    ghost = sources["ghost"]
    weapon = sources["weapon"]
    combat = sources["combat"]

    begin = avfx.find("/* Splash particle burst.")
    end = avfx.find("static cvar_t *avfx_weapon_impact_cvar_for_", begin)
    need(failures, begin >= 0 and end > begin,
         "cannot isolate the AVFX water-impact particle block")
    water = avfx[begin:end] if begin >= 0 and end > begin else ""

    need(failures, f"#define {WATER_COLOR} 0xb0" in water,
         "named stock blue-water palette constant is missing or not 0xb0")
    blood_count = len(re.findall(r"(?i)\b0xe8\b", water))
    need(failures, blood_count == 0,
         f"AVFX water-impact block still contains {blood_count} blood-palette 0xe8 use(s)")
    named_uses = water.count(WATER_COLOR) - (1 if f"#define {WATER_COLOR}" in water else 0)
    need(failures, named_uses == 8,
         f"expected 8 named blue-water emissions, found {named_uses}")
    need(failures, len(re.findall(r"(?i)\b0xe0\b", water)) == 9,
         "intentional secondary 0xe0 weapon-highlight layers changed")
    # Q2PRO-X 1.6 SPRGB-1 added an explicit AVFX family argument to these
    # callsites, so the patterns are whitespace/line-break tolerant and assert
    # BOTH the water palette and the AVFX ownership that keeps it out of the
    # standard-particle domain.
    need(failures,
         re.search(r"CL_ParticleEffect\(\s*PFAM_WPN_WATER_DROPLETS\s*,\s*pos\s*,"
                   r"\s*side\s*,\s*" + WATER_COLOR + r"\s*,\s*30\s*\)",
                   water) is not None,
         "rocket radial water spray does not use the named blue-water palette "
         "under the AVFX water-droplet family")
    need(failures, "int palette_byte" in water
         and re.search(r"CL_ParticleEffect\(\s*fam\s*,\s*pos\s*,\s*dir\s*,"
                       r"\s*palette_byte\s*,\s*count\s*\)", water) is not None,
         "water splash helper lost its existing per-layer palette seam")

    # True flesh remains independent, including bodies hit through water.
    need(failures,
         re.search(r"CL_ParticleEffect\(\s*PFAM_BLOOD_RED\s*,\s*event->pos\s*,"
                   r"\s*event->dir\s*,\s*0xe8\s*,\s*60\s*\)", tent) is not None,
         "TE_BLOOD no longer retains the blood palette under the standard "
         "red-blood family")
    need(failures, "r = splash_color[te.color];" in tent,
         "stock TE_SPLASH no longer uses the protocol liquid palette")
    need(failures,
         len(re.findall(r"CL_ParticleEffect\(\s*PFAM_BLOOD_RED\s*,\s*tr\.endpos\s*,"
                        r"\s*tr\.plane\.normal\s*,\s*0xe8\s*,\s*60\s*\)",
                        ghost)) == 2,
         "predicted player flesh hits no longer retain both blood paths")
    need(failures,
         len(re.findall(r"CL_ParticleEffect\(\s*PFAM_WILDLIFE_BLOOD\s*,"
                        r"\s*ev\.origin\s*,\s*ev\.normal\s*,\s*0xe8\s*,"
                        r"\s*count\s*\)", avfx)) == 3,
         "intentional AVFX wildlife blood paths changed")
    need(failures,
         "tr = gi.trace(water_start, NULL, NULL, end, self, MASK_SHOT);" in weapon
         and "T_Damage(tr.ent, self, self, aimdir, tr.endpos, tr.plane.normal, damage, kick, DAMAGE_BULLET, mod);" in weapon,
         "server bullet path no longer reaches damageable bodies through water")
    need(failures, "SpawnDamage(TE_BLOOD, point, normal, take);" in combat,
         "server flesh damage no longer emits real blood")

    # Persistent heavy-weapon damage and transient liquid feedback must never
    # share an anchor again.  The former follows the shot to an adjacent solid
    # BSP hit; the latter remains on the visible water plane.
    need(failures,
         "avfx_weapon_stain_target_t" in avfx
         and "avfx_weapon_stain_spawn_target_" in avfx,
         "explicit rigid weapon-stain target seam is missing")
    need(failures,
         len(re.findall(r"avfx_weapon_persistent_stain_emit_\(WSG_[A-Z]+,\s*"
                        r"stain_target,\s*seed\)", water)) == 4
         and avfx.count("avfx_weapon_stain_spawn_target_(target,") == 4,
         "all four heavy water weapons do not use the centralized rigid stain target")
    need(failures,
         "avfx_weapon_stain_spawn_(pos, normal" not in water,
         "a heavy water weapon still anchors its persistent stain to effect_pos")
    need(failures,
         re.search(r"avfx_weapon_stain_target_from_path_\(.*?"
                   r"VectorMA\(end,\s*24\.0f,\s*dir,\s*trace_end\).*?"
                   r"Distance\(tr\.endpos,\s*end\)\s*>\s*28\.0f",
                   avfx, re.S) is not None,
         "rigid target no longer requires a solid hit adjacent to the endpoint")
    need(failures,
         re.search(r"avfx_weapon_water_path_\(.*?bool\s+terminal_impact.*?"
                   r"have_target\s*=\s*terminal_impact\s*&&\s*"
                   r"avfx_weapon_stain_target_from_path_\(start,\s*end,.*?"
                   r"avfx_weapon_water_impact_\(wsg,\s*end,\s*hit_dir,\s*"
                   r"have_target\s*\?\s*&target\s*:\s*NULL,\s*false\)",
                   avfx, re.S) is not None,
         "terminal water-impact path discards its solid stain target")
    need(failures,
         re.search(r"CL_AVFX_WeaponWaterEntryPath\(.*?"
                   r"avfx_weapon_water_path_\(wsg,\s*start,\s*end,\s*hit_dir,"
                   r"\s*false\)", avfx, re.S) is not None
         and re.search(r"avfx_weapon_projectile_tracker_frame_\(.*?"
                       r"CL_AVFX_WeaponWaterEntryPath\(", avfx, re.S) is not None,
         "tracked projectile water entry is not isolated from terminal impacts")
    need(failures,
         re.search(r"if\s*\(gap\s*>\s*0\s*&&\s*"
                   r"!avfx_weapon_impact_visual_ok_\(wsg,\s*gap\)\).*?"
                   r"avfx_weapon_persistent_stain_emit_\(wsg,\s*"
                   r"dispatch_stain,\s*seed\)", avfx, re.S) is not None,
         "transient rate cap can still discard a confirmed persistent stain")
    need(failures,
         re.search(r"CL_AVFX_WeaponWaterImpactBspWaterDirect\(.*?"
                   r"avfx_weapon_impact_emit_bsp_water_direct_"
                   r"\(wsg,\s*effect_pos,\s*hit_dir,\s*NULL\)",
                   avfx, re.S) is not None,
         "TE_SPLASH entry path can manufacture a persistent solid stain")
    need(failures,
         re.search(r"surface_kind\s*==\s*AVFX_WPN_SURFACE_AVFX_PUDDLE.*?"
                   r"dispatch_stain\s*=\s*&puddle_target", avfx, re.S)
         is not None,
         "accepted thin AVFX-puddle stain behavior was not preserved")
    need(failures,
         "CL_AVFX_WeaponWaterBedForFixture" in avfx
         and "CL_AVFX_WeaponWaterEntryPath(wsg, start, entry_end, hit_dir)" in avfx
         and "CL_AVFX_WeaponWaterImpactPath(wsg, start, end, hit_dir)" in avfx
         and "out->stain_count = avfx_weapon_stain_count" in avfx
         and "out->ripple_count = avfx_ripple_fx_count" in avfx,
         "water-bed regression seam does not drive entry then impact and observe both real pools")

    need(failures,
         re.search(r"if\s*\(!water_entry\s*&&\s*surface_kind\s*==\s*"
                   r"AVFX_WPN_SURFACE_BSP_WATER\)\s*\{\s*"
                   r"avfx_weapon_persistent_stain_emit_\(wsg,\s*stain_target,\s*seed\);"
                   r"(?:(?!avfx_weapon_impact_dispatch_).)*?return;", avfx, re.S) is not None,
         "terminal BSP-water impact can still emit a second surface transient")
    need(failures,
         re.search(r"avfx_segment_first_bsp_water_entry_\(.*?"
                   r"bool prev_water = avfx_contents_is_water\(\s*"
                   r"CM_PointContents\(start,.*?for \(int i = 1;", avfx, re.S) is not None,
         "a submerged segment start is still manufactured into a water entry")
    rail = tent[tent.find('case TE_RAILTRAIL:'):tent.find('case TE_GRENADE_EXPLOSION:')]
    need(failures,
         0 <= rail.find('CL_AVFX_WeaponWaterEntryPath(WSG_RAILGUN, te.pos1, te.pos2, te.dir);')
         < rail.find('CL_AVFX_WeaponWaterImpactPath(WSG_RAILGUN, te.pos1, te.pos2, te.dir);')
         < rail.find('if (act == WFX_TE_SKIP)'),
         "authoritative rail lost its one real crossing before terminal/WFX suppression")

    return failures


def load_sources(root: Path) -> dict[str, str]:
    return {
        "avfx": read(root, "src/client/avfx.c"),
        "tent": read(root, "src/client/tent.c"),
        "ghost": read(root, "src/client/ghost.c"),
        "weapon": read(root, "src/game/g_weapon.c"),
        "combat": read(root, "src/game/g_combat.c"),
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, default=DEFAULT_ROOT)
    args = parser.parse_args()
    failures = check_sources(load_sources(args.repo.resolve()))
    print(f"AVFX WEAPON WATER NO-BLOOD CONTRACT: {len(failures)} failures")
    for failure in failures:
        print("RED :", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
