#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate the Q2PRO-X 1.6 Player Contact Effects Factory presets.

The shipped Factory profiles are complete technical seeds derived from the
ONE descriptor registry (src/client/avfx_contact_preset_data.inc), so a preset
can never drift from the cvar universe the engine registers:

  baseq2/q2pro-x/contact_fx/factory/basic/cf_b_balanced.cfg
  baseq2/q2pro-x/contact_fx/factory/extra/cf_x_cinematic.cfg
  baseq2/q2pro-x/contact_fx/factory/extra/cf_x_bloody_world.cfg  (PO snapshot)

The file layout matches the snapshot writer in src/client/avfx_contact_preset.c
exactly (TZ section 9.3): the trusted-change wrapper, the `cl_avfx` activation
prerequisite, every preset-owned cvar sorted case-insensitively and written
once, then `avfx_contact_reset`, then the closing wrapper.  Nothing from the
ordinary AVFX, music, mod or surface domains appears.

`--check-only` regenerates in memory and byte-compares, so a stale seed is RED.

Run: python tools/build_avfx_contact_factory_presets.py [--check-only]
"""

import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_INC = os.path.join(REPO, "src", "client", "avfx_contact_preset_data.inc")
OUT_ROOT = os.path.join(REPO, "baseq2", "q2pro-x", "contact_fx", "factory")

WEAPON_SUFFIXES = ("enable", "live_blood", "corpse_blood", "decal",
                   "vaporize", "debris", "debris_size")

# Immutable per-tier safety ceilings, mirrored from cp_tier[] in
# src/client/avfx_contact_preset.c.  The Extra seed sets the user caps to the
# Extra tier so the profile is not silently clipped by its own budget.
EXTRA_TIER_CAPS = {
    "cl_avfx_contact_max_droplets": "1536",
    "cl_avfx_contact_max_collision_probes": "320",
    "cl_avfx_contact_max_model_marks": "160",
    "cl_avfx_contact_max_surface_blood": "768",
    "cl_avfx_contact_max_decals": "1024",
    "cl_avfx_contact_max_vapor": "256",
    "cl_avfx_contact_max_debris": "1024",
}

# TZ section 9.2: the Cinematic Extra seed keeps the same weapon semantics and
# changes only these.
CINEMATIC_OVERRIDES = {
    "cl_avfx_contact_quality": "3",
    "cl_avfx_contact_blood_amount": "1.35",
    "cl_avfx_contact_blood_size": "1.10",
    "cl_avfx_contact_blood_surface_lifetime": "150",
    "cl_avfx_contact_blood_corpse_lifetime": "180",
    "cl_avfx_contact_decal_lifetime": "240",
}
CINEMATIC_OVERRIDES.update(EXTRA_TIER_CAPS)

# PO 2026-08-29 - "Bloody World" (RU "Кровавый мир"): the PO's own contact
# snapshot promoted to a shipped Extra profile, value for value.  Taken from
# q2pro-x.local.cfg at 00:48 (147 preset-owned cvars + the layer switch).
BLOODY_WORLD_OVERRIDES = {
    # PO 2026-10-22: this profile alone enables every Contact source.
    "cl_avfx_contact_source_player": "1",
    "cl_avfx_contact_source_demos": "1",
    "cl_avfx_contact_source_monsters": "1",
    "cl_avfx_contact_source_multiplayer": "1",
    "cl_avfx_contact": "1",
    "cl_avfx_contact_blood": "1",
    "cl_avfx_contact_blood_alpha": "1",
    "cl_avfx_contact_blood_amount": "3",
    "cl_avfx_contact_blood_b": "0",
    "cl_avfx_contact_blood_corpse": "1",
    "cl_avfx_contact_blood_corpse_flow": "1.250000",
    "cl_avfx_contact_blood_corpse_lifetime": "600",
    "cl_avfx_contact_blood_drag": "1.00",
    "cl_avfx_contact_blood_g": "0",
    "cl_avfx_contact_blood_gravity": "1.050000",
    "cl_avfx_contact_blood_model": "1",
    "cl_avfx_contact_blood_model_lifetime": "600",
    "cl_avfx_contact_blood_model_reflection": "0",
    "cl_avfx_contact_blood_model_reflection_actors": "0",
    "cl_avfx_contact_blood_model_reflection_armor": "0",
    "cl_avfx_contact_blood_model_reflection_items": "0",
    "cl_avfx_contact_blood_model_reflection_projectiles": "0",
    "cl_avfx_contact_blood_model_reflection_quality": "4",
    "cl_avfx_contact_blood_model_reflection_strength": "1",
    "cl_avfx_contact_blood_model_reflection_weapons": "0",
    "cl_avfx_contact_blood_r": "0.750000",
    "cl_avfx_contact_blood_reflection_distort": "0.400000",
    "cl_avfx_contact_blood_reflection_distort_speed": "1.00",
    "cl_avfx_contact_blood_scene_reflection": "1",
    "cl_avfx_contact_blood_scene_reflection_quality": "3",
    "cl_avfx_contact_blood_scene_reflection_strength": "1",
    "cl_avfx_contact_blood_size": "2.700000",
    "cl_avfx_contact_blood_spray": "1",
    "cl_avfx_contact_blood_spread": "2.500000",
    "cl_avfx_contact_blood_surface": "1",
    "cl_avfx_contact_blood_surface_lifetime": "600",
    "cl_avfx_contact_blood_sustained": "3",
    "cl_avfx_contact_blood_velocity": "1.100000",
    "cl_avfx_contact_blood_viscosity": "0.700000",
    "cl_avfx_contact_blood_water": "1",
    "cl_avfx_contact_debris": "1",
    "cl_avfx_contact_debris_amount": "3",
    "cl_avfx_contact_debris_gravity": "1.00",
    "cl_avfx_contact_debris_lifetime": "5",
    "cl_avfx_contact_debris_size": "1.100000",
    "cl_avfx_contact_decal_alpha": "0.950000",
    "cl_avfx_contact_decal_lifetime": "900",
    "cl_avfx_contact_decal_roughness": "1.500000",
    "cl_avfx_contact_decal_size": "1.250000",
    "cl_avfx_contact_decals": "1",
    "cl_avfx_contact_distance": "8176",
    "cl_avfx_contact_lod": "2",
    "cl_avfx_contact_max_collision_probes": "320",
    "cl_avfx_contact_max_debris": "512",
    "cl_avfx_contact_max_decals": "1534",
    "cl_avfx_contact_max_droplets": "1734",
    "cl_avfx_contact_max_model_marks": "232",
    "cl_avfx_contact_max_surface_blood": "1020",
    "cl_avfx_contact_max_targets": "64",
    "cl_avfx_contact_max_vapor": "256",
    "cl_avfx_contact_quality": "3",
    "cl_avfx_contact_vapor_heat_haze": "1",
    "cl_avfx_contact_vapor_residue": "1.00",
    "cl_avfx_contact_vapor_residue_lifetime": "6",
    "cl_avfx_contact_vapor_smoke": "0.650000",
    "cl_avfx_contact_vapor_smoke_height": "0.550000",
    "cl_avfx_contact_vapor_smoke_lifetime": "3",
    "cl_avfx_contact_vaporize": "1",
    "cl_avfx_contact_weapon_bfg_corpse_blood": "0.00",
    "cl_avfx_contact_weapon_bfg_debris": "4",
    "cl_avfx_contact_weapon_bfg_debris_size": "4",
    "cl_avfx_contact_weapon_bfg_decal": "2.00",
    "cl_avfx_contact_weapon_bfg_enable": "1",
    "cl_avfx_contact_weapon_bfg_live_blood": "0.00",
    "cl_avfx_contact_weapon_bfg_vaporize": "1",
    "cl_avfx_contact_weapon_blaster_corpse_blood": "1.450000",
    "cl_avfx_contact_weapon_blaster_debris": "0.30",
    "cl_avfx_contact_weapon_blaster_debris_size": "0.65",
    "cl_avfx_contact_weapon_blaster_decal": "0.850000",
    "cl_avfx_contact_weapon_blaster_enable": "1",
    "cl_avfx_contact_weapon_blaster_live_blood": "1.800000",
    "cl_avfx_contact_weapon_blaster_vaporize": "1",
    "cl_avfx_contact_weapon_chaingun_corpse_blood": "1.00",
    "cl_avfx_contact_weapon_chaingun_debris": "0.32",
    "cl_avfx_contact_weapon_chaingun_debris_size": "1.00",
    "cl_avfx_contact_weapon_chaingun_decal": "3",
    "cl_avfx_contact_weapon_chaingun_enable": "1",
    "cl_avfx_contact_weapon_chaingun_live_blood": "1.75",
    "cl_avfx_contact_weapon_chaingun_vaporize": "0",
    "cl_avfx_contact_weapon_generic_corpse_blood": "0.85",
    "cl_avfx_contact_weapon_generic_debris": "0.30",
    "cl_avfx_contact_weapon_generic_debris_size": "0.70",
    "cl_avfx_contact_weapon_generic_decal": "0.75",
    "cl_avfx_contact_weapon_generic_enable": "1",
    "cl_avfx_contact_weapon_generic_live_blood": "0.75",
    "cl_avfx_contact_weapon_generic_vaporize": "0",
    "cl_avfx_contact_weapon_grenadelauncher_corpse_blood": "1.80",
    "cl_avfx_contact_weapon_grenadelauncher_debris": "1.65",
    "cl_avfx_contact_weapon_grenadelauncher_debris_size": "1.60",
    "cl_avfx_contact_weapon_grenadelauncher_decal": "1.60",
    "cl_avfx_contact_weapon_grenadelauncher_enable": "1",
    "cl_avfx_contact_weapon_grenadelauncher_live_blood": "0.85",
    "cl_avfx_contact_weapon_grenadelauncher_vaporize": "0",
    "cl_avfx_contact_weapon_handgrenade_corpse_blood": "1.70",
    "cl_avfx_contact_weapon_handgrenade_debris": "1.55",
    "cl_avfx_contact_weapon_handgrenade_debris_size": "1.55",
    "cl_avfx_contact_weapon_handgrenade_decal": "1.50",
    "cl_avfx_contact_weapon_handgrenade_enable": "1",
    "cl_avfx_contact_weapon_handgrenade_live_blood": "0.85",
    "cl_avfx_contact_weapon_handgrenade_vaporize": "0",
    "cl_avfx_contact_weapon_hyperblaster_corpse_blood": "2.350000",
    "cl_avfx_contact_weapon_hyperblaster_debris": "0.45",
    "cl_avfx_contact_weapon_hyperblaster_debris_size": "1.00",
    "cl_avfx_contact_weapon_hyperblaster_decal": "1.750000",
    "cl_avfx_contact_weapon_hyperblaster_enable": "1",
    "cl_avfx_contact_weapon_hyperblaster_live_blood": "1.350000",
    "cl_avfx_contact_weapon_hyperblaster_vaporize": "1",
    "cl_avfx_contact_weapon_machinegun_corpse_blood": "0.90",
    "cl_avfx_contact_weapon_machinegun_debris": "0.30",
    "cl_avfx_contact_weapon_machinegun_debris_size": "0.65",
    "cl_avfx_contact_weapon_machinegun_decal": "2.500000",
    "cl_avfx_contact_weapon_machinegun_enable": "1",
    "cl_avfx_contact_weapon_machinegun_live_blood": "1.05",
    "cl_avfx_contact_weapon_machinegun_vaporize": "0",
    "cl_avfx_contact_weapon_railgun_corpse_blood": "1.10",
    "cl_avfx_contact_weapon_railgun_debris": "1.90",
    "cl_avfx_contact_weapon_railgun_debris_size": "1.75",
    "cl_avfx_contact_weapon_railgun_decal": "1.60",
    "cl_avfx_contact_weapon_railgun_enable": "1",
    "cl_avfx_contact_weapon_railgun_live_blood": "0.90",
    "cl_avfx_contact_weapon_railgun_vaporize": "0",
    "cl_avfx_contact_weapon_rocketlauncher_corpse_blood": "1.90",
    "cl_avfx_contact_weapon_rocketlauncher_debris": "3",
    "cl_avfx_contact_weapon_rocketlauncher_debris_size": "2.800000",
    "cl_avfx_contact_weapon_rocketlauncher_decal": "1.80",
    "cl_avfx_contact_weapon_rocketlauncher_enable": "1",
    "cl_avfx_contact_weapon_rocketlauncher_live_blood": "0.85",
    "cl_avfx_contact_weapon_rocketlauncher_vaporize": "0",
    "cl_avfx_contact_weapon_shotgun_corpse_blood": "1.10",
    "cl_avfx_contact_weapon_shotgun_debris": "0.20",
    "cl_avfx_contact_weapon_shotgun_debris_size": "0.65",
    "cl_avfx_contact_weapon_shotgun_decal": "1.20",
    "cl_avfx_contact_weapon_shotgun_enable": "1",
    "cl_avfx_contact_weapon_shotgun_live_blood": "1.15",
    "cl_avfx_contact_weapon_shotgun_vaporize": "0",
    "cl_avfx_contact_weapon_supershotgun_corpse_blood": "1.25",
    "cl_avfx_contact_weapon_supershotgun_debris": "1.400000",
    "cl_avfx_contact_weapon_supershotgun_debris_size": "1.950000",
    "cl_avfx_contact_weapon_supershotgun_decal": "1.750000",
    "cl_avfx_contact_weapon_supershotgun_enable": "1",
    "cl_avfx_contact_weapon_supershotgun_live_blood": "1.45",
    "cl_avfx_contact_weapon_supershotgun_vaporize": "0"
}


def read_registry():
    """Return [(name, default)] for every PRESET-OWNED descriptor."""
    entries = []
    with open(DATA_INC, "r", encoding="utf-8") as fh:
        for line in fh:
            s = line.strip()
            m = re.match(r'Q2PX_CONTACT_CVAR\(\s*"([^"]+)"\s*,\s*"([^"]*)"\s*,'
                         r'\s*\w+\s*,[^,]+,[^,]+,\s*\w+\s*,\s*(\w+)\s*\)', s)
            if m:
                if m.group(3) != "OWNED":
                    continue
                entries.append((m.group(1), m.group(2)))
                continue
            m = re.match(r'Q2PX_CONTACT_WEAPON\(\s*([a-z0-9_]+)\s*,\s*[A-Z0-9_]+\s*,'
                         r'\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,'
                         r'\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,'
                         r'\s*"([^"]*)"\s*,\s*"([^"]*)"\s*\)', s)
            if m:
                wid = m.group(1)
                values = m.group(2, 3, 4, 5, 6, 7, 8)
                for suffix, value in zip(WEAPON_SUFFIXES, values):
                    entries.append(
                        (f"cl_avfx_contact_weapon_{wid}_{suffix}", value))
    return entries


def render(title, entries, overrides):
    lines = []
    lines.append("// Q2PRO-X 1.6 Player Contact Effects - Factory preset: "
                 f"{title}")
    lines.append("// GENERATED by tools/build_avfx_contact_factory_presets.py "
                 "- DO NOT EDIT.")
    lines.append("// Shipped read-only content.  It touches only the "
                 "cl_avfx_contact domain:")
    lines.append("// no ordinary AVFX cvar, no music, no mod policy, no "
                 "surface dataset.")
    lines.append("q2prox_cfg_preset_apply")
    lines.append("// The layer needs the AVFX umbrella on.  cl_avfx stays "
                 "owned by the ordinary")
    lines.append("// preset domain; this is an activation prerequisite, not a "
                 "claim of ownership.")
    lines.append('set cl_avfx "1"')
    for name, default in sorted(entries, key=lambda kv: kv[0].lower()):
        value = overrides.get(name, default)
        lines.append(f'set {name} "{value}"')
    lines.append("// Clear the contact transient state after the cvar load.")
    lines.append("avfx_contact_reset")
    lines.append("q2prox_cfg_preset_apply")
    return "\n".join(lines) + "\n"


PRESETS = [
    ("basic/cf_b_balanced.cfg", "Balanced", {}),
    ("extra/cf_x_cinematic.cfg", "Cinematic Extra", CINEMATIC_OVERRIDES),
    ("extra/cf_x_bloody_world.cfg", "Bloody World", BLOODY_WORLD_OVERRIDES),
]


def main():
    check_only = "--check-only" in sys.argv
    entries = read_registry()
    if not entries:
        print("AVFX CONTACT FACTORY: RED - the descriptor registry is empty")
        return 1

    names = [n for n, _ in entries]
    if len(set(names)) != len(names):
        print("AVFX CONTACT FACTORY: RED - a cvar name is registered twice")
        return 1

    failures = 0
    for rel, title, overrides in PRESETS:
        path = os.path.join(OUT_ROOT, rel)
        text = render(title, entries, overrides)
        for key in overrides:
            if key not in names:
                print(f"AVFX CONTACT FACTORY: RED - override '{key}' is not a "
                      f"registered contact cvar")
                failures += 1
        if check_only:
            if not os.path.exists(path):
                print(f"AVFX CONTACT FACTORY: RED - missing {rel}")
                failures += 1
                continue
            with open(path, "r", encoding="utf-8", newline="") as fh:
                existing = fh.read()
            if existing != text:
                print(f"AVFX CONTACT FACTORY: RED - {rel} is stale")
                failures += 1
            else:
                print(f"  {rel:<28} {len(entries)} cvars OK")
            continue
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
        print(f"  {rel:<28} {len(entries)} cvars written")

    if failures:
        print("AVFX CONTACT FACTORY: RED")
        return 1
    print("AVFX CONTACT FACTORY: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
