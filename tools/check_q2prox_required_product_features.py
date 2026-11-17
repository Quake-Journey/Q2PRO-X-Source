#!/usr/bin/env python3
"""Stop a Q2PRO-X release/package when a required product feature vanished.

This is an integration boundary, not a unit check: it verifies the canonical
source tree, the built executable, and (when supplied) the deployed runtime
menus which a tester actually receives.  It intentionally uses independent
literal product requirements so building from the wrong Git worktree cannot
make both the product and its guard silently agree on the same omission.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path


REQUIRED_GAME_STATS_SOURCES = (
    "src/client/demo_library.c",
    "src/client/demo_library_query.c",
    "src/client/demo_match_facts.c",
    "src/client/demo_offline_decoder.c",
    "src/client/demo_scoreboard.c",
    "src/client/game_stats_fixture.c",
    "src/client/game_stats_intro.c",
    "src/client/game_stats_overlay.c",
    "inc/client/demo_library.h",
    "inc/client/demo_match_facts.h",
    "inc/client/demo_offline_decoder.h",
    "inc/client/demo_scoreboard.h",
    "src/client/game_stats_intro.h",
    "src/client/game_stats_overlay.h",
)

CANONICAL_MENUS = (
    "q2pro-x.menu",
    "q2pro-x.menu2",
    "q2pro-x-mp.menu2",
)

MENU_MARKERS = (
    b"pushmenu q2prox_game_statistics",
    b"game_stats_open",
    b"game_stats_toggle",
    b"cl_game_stats_auto",
    b"cl_game_stats_intro",
)

EXE_MARKERS = (
    b"cl_console_categories\0",
    b"console_categories_fixture\0",
    b"game_stats_open\0",
    b"game_stats_results\0",
    b"cl_game_stats_auto\0",
    b"cl_game_stats_intro\0",
)

REQUIRED_OWN_HIT_SOURCES = (
    "src/client/own_hit_filter_core.c",
    "src/client/own_hit_filter_core.h",
    "tools/check_q2prox_own_hit_visibility_contract.py",
    "tools/check_own_hit_filter_core.py",
    "tools/own_hit_filter_core_test.c",
)

OWN_HIT_MENU_MARKERS = (
    b"Own blood / armor",
    b"cl_own_blood",
)

OWN_HIT_EXE_MARKERS = (
    b"cl_own_blood\0",
    b"ordinary armor-hit visuals",
)

SPARKQ2_AMD_SURFACE_EXE_MARKERS = (
    b"q2px_sm_dwdx",
    b"q2px_sm_dwdy",
)

# AVFX Surface Coverings.  Same reason as the Game Statistics block: a deploy
# assembled from a worktree that does not contain this feature must be stopped
# before it overwrites a Release that does.
REQUIRED_COVERINGS_SOURCES = (
    "src/client/avfx_surface_coverings.c",
    "src/client/avfx_surface_coverings.h",
    "src/client/avfx_surface_coverings_catalog.inc",
    "src/client/ui/coverings_picker.c",
    "baseq2/q2pro-x/avfx/surface_materials/coverings_v1.avsm",
    "baseq2/q2pro-x/pics/coverings_floor_thumbs.png",
    "baseq2/q2pro-x/pics/coverings_wall_thumbs.png",
)

COVERINGS_MENU_MARKERS = (
    b"pushmenu q2prox_avfx_coverings_pick_floor",
    b"pushmenu q2prox_avfx_coverings_pick_wall",
    b"cl_avfx_surface_materials_coverings_order",
)

COVERINGS_EXE_MARKERS = (
    b"cl_avfx_surface_materials_floor_surfaces" + bytes(1),
    b"cl_avfx_surface_materials_wall_surfaces" + bytes(1),
    b"q2px_cov_layer",
)

REQUIRED_SURFACE_VOLUMES_SOURCES = (
    "src/client/avfx_surface_volumes.c",
    "src/client/avfx_surface_volumes.h",
    "src/refresh/avfx_surface_volumes.c",
    "src/refresh/avfx_surface_volumes.h",
)

SURFACE_VOLUMES_MENU_MARKERS = (
    b"begin q2prox_avfx_surface_volumes",
    b"pushmenu q2prox_avfx_surface_volumes",
    b"avfx_surface_volumes_editor",
    b"avfx_surface_volumes_info",
)

SURFACE_VOLUMES_EXE_MARKERS = (
    b"cl_avfx_surface_volumes\0",
    b"cl_avfx_surface_volumes_quality\0",
    b"cl_avfx_surface_volumes_gpu_budget_ms\0",
    b"cl_avfx_surface_volumes_max_lobes\0",
    b"cl_avfx_surface_volumes_lod\0",
    b"avfx_surface_volumes_editor\0",
    b"avfx_surface_volumes_save\0",
    b"avfx_surface_volumes_revert\0",
    b"avfx_surface_volumes_info\0",
    b"q2pro-x/avfx/surface_volumes/",
)

REQUIRED_PRESET_GENERATOR_SOURCES = (
    "src/client/avfx_preset_generator.c",
    "src/client/avfx_preset_generator.h",
    "src/client/avfx_preset_generator_core.c",
    "src/client/avfx_preset_generator_core.h",
    "src/client/avfx_preset_generator_data.inc",
)

PRESET_GENERATOR_MENU_MARKERS = (
    b"begin q2prox_avfx_generator",
    b"pushmenu q2prox_avfx_generator",
    b"cl_avfx_preset_generate",
    b"cl_avfxgen_traffic",
    b"cl_avfxgen_materials",
    b"cl_avfxgen_wildlife",
)

PRESET_GENERATOR_EXE_MARKERS = (
    b"cl_avfx_preset_generate\0",
    b"cl_avfxgen_quality\0",
    b"cl_avfxgen_chaos\0",
    b"cl_avfxgen_celestial\0",
    b"cl_avfxgen_traffic\0",
    b"cl_avfxgen_materials\0",
    b"cl_avfxgen_wildlife\0",
)

# Q2PRO-X 1.6 PCE-1. These literals are intentionally independent from the
# Contact generators and manifests: a wrong worktree or half-copied Release
# must not be able to validate itself.
REQUIRED_PCE_SOURCES = (
    "src/client/avfx_contact.c",
    "src/client/avfx_contact_core.c",
    "src/client/avfx_contact_material.c",
    "src/client/avfx_contact_preset.c",
    "src/refresh/avfx_contact.c",
    "src/refresh/avfx_contact_geo_cache.c",
    "src/refresh/avfx_contact_wound_batch.c",
    "src/refresh/avfx_liquid_planar.c",
    "baseq2/q2pro-x/data/contact_fx/blood_masks.png",
    "baseq2/q2pro-x/data/contact_fx/impact_masks.png",
    "baseq2/q2pro-x/data/contact_fx/vapor_noise.png",
)

PCE_MENU_MARKERS = (
    b"begin q2prox_avfx_contact_sources",
    b"cl_avfx_contact_source_player",
    b"cl_avfx_contact_source_demos",
    b"cl_avfx_contact_source_monsters",
    b"cl_avfx_contact_source_multiplayer",
    b"begin q2prox_avfx_contact_presets",
    b"begin q2prox_avfx_contact_settings",
    b"cl_avfx_contact_blood_scene_reflection",
    b"cl_avfx_contact_weapon_bfg_vaporize",
)

PCE_EXE_MARKERS = (
    b"cl_avfx_contact_source_player\0",
    b"cl_avfx_contact_source_demos\0",
    b"cl_avfx_contact_source_monsters\0",
    b"cl_avfx_contact_source_multiplayer\0",
    b"cl_avfx_contact\0",
    b"cl_avfx_contact_blood_scene_reflection\0",
    b"cl_avfx_contact_weapon_bfg_vaporize\0",
    b"cl_avfx_contact_preset_load_factory\0",
    b"q2pro-x/contact_fx/factory/",
)

# Q2PRO-X 1.6 SPRGB-1: one Standard endpoint and one far AVFX endpoint prove
# both ownership domains survived, while the reset command and session-only
# activation diagnostic cover the other accepted public seams.
REQUIRED_SPRGB_SOURCES = (
    "src/client/q2prox_particle_family.c",
    "src/client/q2prox_particle_fixture.c",
    "src/client/q2prox_particle_families.inc",
    "tools/q2prox_particle_family_catalog.py",
    "tools/check_q2prox_particle_family_contract.py",
)

SPRGB_MENU_MARKERS = (
    b"begin q2prox_particle_colors",
    b"begin q2prox_pfx_f_blood_red",
    b"cl_particle_blood_red_enable",
    b"cl_avfx_particle_rgb_meteor_debris_energy_custom",
)

SPRGB_EXE_MARKERS = (
    b"cl_particle_rgb_enable\0",
    b"cl_particle_blood_red_enable\0",
    b"cl_avfx_particle_rgb_meteor_debris_energy_custom\0",
    b"q2prox_particle_reset\0",
    b"vid_activation_debug\0",
)


def check_source(repo: Path, failures: list[str]) -> None:
    for rel in REQUIRED_GAME_STATS_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required Game Statistics source missing: {rel}")
    for rel in REQUIRED_COVERINGS_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required Surface Coverings product missing: {rel}")
    for rel in REQUIRED_SURFACE_VOLUMES_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required Surface Volumes product missing: {rel}")
    for rel in REQUIRED_PRESET_GENERATOR_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required AVFX Preset Generator product missing: {rel}")
    for rel in REQUIRED_OWN_HIT_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required own-hit visibility product missing: {rel}")
    for rel in REQUIRED_PCE_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required PCE-1 product missing: {rel}")
    for rel in REQUIRED_SPRGB_SOURCES:
        if not (repo / rel).is_file():
            failures.append(f"required SPRGB-1 product missing: {rel}")

    meson = repo / "meson.build"
    if not meson.is_file():
        failures.append("meson.build missing")
    else:
        data = meson.read_bytes()
        for rel in (REQUIRED_GAME_STATS_SOURCES
                    + REQUIRED_SURFACE_VOLUMES_SOURCES
                    + REQUIRED_PRESET_GENERATOR_SOURCES
                    + REQUIRED_OWN_HIT_SOURCES
                    + REQUIRED_PCE_SOURCES
                    + REQUIRED_SPRGB_SOURCES):
            if (not rel.startswith("src/")
                    or rel.endswith((".h", ".inc"))):
                continue
            if rel.encode("ascii") not in data:
                failures.append(f"required product source absent from Meson: {rel}")

    ui = repo / "src/client/ui"
    check_menus(ui, "canonical", failures)

    shader = repo / "src/refresh/shader.c"
    derivative_guard = Path(__file__).resolve().parent / \
        "check_avfx_surface_material_derivative_control_flow.py"
    if not shader.is_file():
        failures.append("required Surface Materials shader source missing: "
                        "src/refresh/shader.c")
    elif not derivative_guard.is_file():
        failures.append("required AMD Surface Materials derivative guard missing")
    else:
        proc = subprocess.run(
            [sys.executable, str(derivative_guard), "--source", str(shader)],
            capture_output=True, text=True,
        )
        if proc.returncode:
            detail = (proc.stdout + proc.stderr).strip().replace("\n", " | ")
            failures.append(
                "sparkq2 AMD Surface Materials derivative fix missing: " + detail)


def check_menus(root: Path, label: str, failures: list[str]) -> None:
    for name in CANONICAL_MENUS:
        path = root / name
        if not path.is_file():
            failures.append(f"{label} menu missing: {path}")
            continue
        data = path.read_bytes()
        feature_markers = ()
        if name in ("q2pro-x.menu2", "q2pro-x-mp.menu2"):
            feature_markers = ((b"cl_console_categories",) + COVERINGS_MENU_MARKERS
                               + SURFACE_VOLUMES_MENU_MARKERS
                               + PRESET_GENERATOR_MENU_MARKERS
                               + PCE_MENU_MARKERS
                               + SPRGB_MENU_MARKERS)
        for marker in MENU_MARKERS + OWN_HIT_MENU_MARKERS + feature_markers:
            if marker not in data:
                failures.append(
                    f"{label} menu {name} lost required marker: "
                    f"{marker.decode('ascii')}")


def check_exe(exe: Path, failures: list[str]) -> None:
    if not exe.is_file():
        failures.append(f"built Q2PRO-X executable missing: {exe}")
        return
    data = exe.read_bytes()
    for marker in EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required Game Statistics command: "
                f"{marker[:-1].decode('ascii')}")
    for marker in COVERINGS_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required Surface Coverings marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))
    for marker in SURFACE_VOLUMES_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required Surface Volumes marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))
    for marker in PRESET_GENERATOR_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required AVFX Preset Generator marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))
    for marker in OWN_HIT_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required own-hit visibility marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))
    for marker in SPARKQ2_AMD_SURFACE_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost sparkq2 AMD Surface Materials fix: "
                f"{marker.decode('ascii')}")
    for marker in PCE_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required PCE-1 marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))
    for marker in SPRGB_EXE_MARKERS:
        if marker not in data:
            failures.append(
                "Q2PRO-X executable lost required SPRGB-1 marker: "
                + marker.decode("ascii", "replace").rstrip(chr(0)))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path,
                        default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--runtime-root", type=Path,
                        help="Release/package root containing baseq2/q2pro-x")
    args = parser.parse_args()

    failures: list[str] = []
    check_source(args.repo.resolve(), failures)
    if args.binary:
        check_exe(args.binary.resolve(), failures)
    if args.runtime_root:
        check_menus(args.runtime_root.resolve() / "baseq2/q2pro-x",
                    "runtime", failures)

    if failures:
        print(f"REQUIRED PRODUCT FEATURES: FAILED ({len(failures)})")
        for failure in failures:
            print(f"  - {failure}")
        return 1

    scopes = ["source"]
    if args.binary:
        scopes.append("EXE")
    if args.runtime_root:
        scopes.append("runtime menus")
    print("REQUIRED PRODUCT FEATURES: OK - " + ", ".join(scopes))
    return 0


if __name__ == "__main__":
    sys.exit(main())
