#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Q2PRO-X 1.6 SPRGB-1 — controlled-RED driver for the particle family contract.

A guard is only evidence once it has been shown to FAIL for the defect it
claims to detect (Hard Rule #38).  This driver applies the SPRGB-1 §14.5
mutation list one at a time, proves the static contract goes RED with the
expected named check, restores the file byte for byte, and finally proves the
whole tree is back to GREEN with a zero diff.

Every mutation is reverted from an in-memory copy of the original bytes, and the
restoration is verified with a SHA-256 comparison, so an interrupted run cannot
leave a mutation behind unnoticed: the summary names any file it could not
restore.

Behavioural mutations that only a running client can catch (an extra random
draw in colour resolution, an early return instead of the Dry Emission Pass) are
driven separately by the runtime fixture; they are listed here with the leg that
catches them so the coverage map stays in one place.

Run: python tools/check_q2prox_particle_family_contract_red.py
"""

from __future__ import annotations

import hashlib
import io
import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUARD = os.path.join(REPO, "tools", "check_q2prox_particle_family_contract.py")

SRC = os.path.join(REPO, "src", "client")
TOOLS = os.path.join(REPO, "tools")


def path(*parts):
    return os.path.join(REPO, *parts)


def MOVE_ENTRY_BELOW_SECTION(text):
    """Move the Standard particles row from above the Video & Sound
    section to below it, keeping exactly one of each row so the ORDER
    invariant - not a duplicate-row count - is what has to notice."""
    block = re.search(
        r"(// >>> GENERATED q2prox standard particles entry[^\n]*\n"
        r".*?// <<< GENERATED q2prox standard particles entry\n)"
        r"(    section --name-ru \"Видео и звук\" \"Video & Sound\"\n)",
        text, re.S)
    if not block:
        return None
    return text.replace(block.group(0),
                        block.group(2) + block.group(1), 1)


def MOVE_WATER_FAMILY_BACK_TO_CROWDED_PARENT(text):
    start = text.find('fam("wpn_water_droplets"')
    end = text.find('\nfam("wpn_water_warm"', start)
    if start < 0 or end < 0:
        return None
    block = text[start:end]
    old = 'avfx_menu="q2prox_avfx_weapon_water_particles"'
    if block.count(old) != 1:
        return None
    return text[:start] + block.replace(
        old, 'avfx_menu="q2prox_avfx_weapon_impacts"', 1) + text[end:]


def OVERFLOW_WATER_PARTICLE_CHILD(text):
    match = re.search(
        r"(begin q2prox_avfx_weapon_water_particles\r?\n)"
        r"(?P<body>.*?)"
        r"(^end\r?$)", text, re.M | re.S)
    if not match:
        return None
    # The accepted page is 274 logical pixels. Fifteen ordinary rows add 150
    # and reproduce the 424px overflow the 421px budget must reject.
    extra = ("    blank\n" * 15)
    if "\r\n" in match.group(0):
        extra = extra.replace("\n", "\r\n")
    replacement = (match.group(1) + match.group("body") + extra
                   + match.group(3))
    return text[:match.start()] + replacement + text[match.end():]


# name, file, exact old text, replacement, checks that MUST turn red
MUTATIONS = [
    ("01 remove the Enable from one RGB family",
     path("src", "client", "q2prox_particle_families.inc"),
     '"cl_particle_blood_red_enable", "cl_particle_rgb_blood_red_custom",',
     '"cl_particle_blood_red_DISABLED", "cl_particle_rgb_blood_red_custom",',
     ("family-controls", "generated-artifacts")),

    ("02 a disabled AVFX family falls through to the Standard adapter",
     path("src", "client", "avfx.c"),
     "            int count = (int)avfx_clampf(6.0f + ev.strength * 10.0f, "
     "4.0f, 24.0f);\n"
     "            CL_ParticleEffect(PFAM_WILDLIFE_BLOOD, ev.origin, ev.normal,",
     "            int count = (int)avfx_clampf(6.0f + ev.strength * 10.0f, "
     "4.0f, 24.0f);\n"
     "            CL_ParticleEffect(PFAM_BLOOD_RED, ev.origin, ev.normal,",
     ("avfx-uses-standard-family",)),

    ("03 the colour master toggles family visibility",
     path("src", "client", "q2prox_particle_family.c"),
     "    out.emit = c->enable ? (c->enable->integer != 0) : true;",
     "    out.emit = (c->enable ? (c->enable->integer != 0) : true)\n"
     "            && pfam_rgb_master && pfam_rgb_master->integer;",
     ("master-not-visibility",)),

    ("04 a composite event is suppressed instead of one sub-family",
     path("src", "client", "effects.c"),
     "    CL_ParticleFamily_BeginPair(pfam_diminishing_trail_[type],\n"
     "                                PFAM_ROCKET_FIRE);",
     "    CL_ParticleFamily_Begin(pfam_diminishing_trail_[type]);",
     ("composite-pair",)),

    ("05 meteor debris is routed through the Standard adapter",
     path("src", "client", "avfx.c"),
     "CL_ParticleEffect(PFAM_METEOR_DEBRIS_WARM, burst_origin, vec3_origin,",
     "CL_ParticleEffect(PFAM_EXPLOSION_GENERIC, burst_origin, vec3_origin,",
     ("avfx-uses-standard-family",)),

    ("06 one AVFX family is registered with the global flag",
     path("src", "client", "q2prox_particle_family.c"),
     "        int flags = (d->owner == PFAM_OWNER_AVFX) ? PFAM_AVFX_FLAGS\n"
     "                                                  : PFAM_STANDARD_FLAGS;",
     "        int flags = PFAM_STANDARD_FLAGS;",
     ("flag-selection",)),

    ("07 a standard cvar lands in the AVFX preset schema",
     path("tools", "q2prox_particle_family_catalog.py"),
     '        p = "cl_particle"\n'
     '        return {\n'
     '            "enable": f"{p}_{f[\'key\']}_enable",',
     '        p = "cl_avfx_particle_standard"\n'
     '        return {\n'
     '            "enable": f"{p}_{f[\'key\']}_enable",',
     ("standard-not-in-avfx-presets", "generated-artifacts")),

    ("08 a family disappears from the Coverage Manifest",
     path("tools", "q2prox_particle_family_catalog.py"),
     'fam("hologram", "expansion", 0xD0,',
     'FAMILY_REMOVED_BY_MUTATION = 1\ndef _skip_hologram(*a, **k):\n    pass\n'
     '_skip_hologram("hologram", "expansion", 0xD0,',
     ("no-unknown-family", "generated-artifacts")),

    ("09 a renderer-wide palette tint",
     path("src", "refresh", "tess.c"),
     "static void GL_DrawParticlePass(int sid_min, int sid_max,",
     "void GL_Q2PX_TintEverything(int i)\n"
     "{\n"
     "    d_8to24table[i & 0xff] = 0xffff00ff;\n"
     "}\n\n"
     "static void GL_DrawParticlePass(int sid_min, int sid_max,",
     ("no-palette-rewrite",)),

    ("10 colour resolution consumes an extra random value",
     path("src", "client", "q2prox_particle_family.c"),
     "    p->color = -1;\n"
     "    for (int i = 0; i < 3; i++) {",
     "    p->color = -1;\n"
     "    (void)Q_rand();\n"
     "    for (int i = 0; i < 3; i++) {",
     ("custom-no-rng",)),

    ("11 the menu action moves below the Video & Sound boundary",
     path("src", "client", "ui", "q2pro-x.menu2"),
     MOVE_ENTRY_BELOW_SECTION,
     None,
     ("menu-entry-position",)),

    ("12 the classic/modern rail bridge is broken",
     path("src", "client", "tent.c"),
     "    CL_ParticleFamily_RailSpiralLegacyChanged(&railspiral_color);",
     "    /* bridge removed by the controlled mutation */",
     ("rail-legacy-to-sliders",)),

    ("13 the Contact-declined replay is bound to a Contact colour",
     path("src", "client", "tent.c"),
     "        CL_ParticleEffect(PFAM_BLOOD_HEAVY, pos, dir, 0xe8, 250);",
     "        if (Cvar_VariableValue(\"cl_avfx_contact_blood_r\") >= 0.0f)\n"
     "            CL_ParticleEffect(PFAM_BLOOD_GREEN, pos, dir, 0xe8, 250);",
     ("contact-replay-standard",)),

    ("14 the Dry Emission Pass is replaced by an early return",
     path("src", "client", "effects.c"),
     "    if (!CL_ParticleFamily_ScopeEmits())\n"
     "        return CL_ParticleFamily_DryAlloc();",
     "    if (!CL_ParticleFamily_ScopeEmits())\n"
     "        return NULL;",
     ("dry-pass",)),

    ("15 a water family returns to the overcrowded parent page",
     path("tools", "q2prox_particle_family_catalog.py"),
     MOVE_WATER_FAMILY_BACK_TO_CROWDED_PARENT,
     None,
     ("avfx-menu-ownership", "generated-artifacts")),

    ("16 the water-particle child is stranded from its semantic parent",
     path("src", "client", "ui", "q2pro-x.menu2"),
     "pushmenu q2prox_avfx_weapon_water_particles",
     "pushmenu q2prox_avfx_weapon_impacts",
     ("menu-avfx-navigation",)),

    ("17 generated AVFX controls overflow their child page",
     path("src", "client", "ui", "q2pro-x.menu2"),
     OVERFLOW_WATER_PARTICLE_CHILD,
     None,
     ("menu-avfx-layout-budget",)),

    ("18 an inline family survives its surrounding Reset button",
     path("src", "client", "avfx.c"),
     '        "cl_avfx_particle_wpn_snow_dust_enable",',
     '        "cl_avfx_particle_wpn_snow_broken",',
     ("menu-avfx-inline-reset",)),

    ("19 an AVFX family page loses its exact family reset",
     path("src", "client", "ui", "q2pro-x.menu2"),
     '"q2prox_particle_reset avfx lightning_debris"',
     '"q2prox_particle_reset avfx lightning_debris_BROKEN"',
     ("menu-avfx-family-reset", "generated-artifacts")),

    ("20 lightning-on-water consumes weapon-water controls again",
     path("src", "client", "avfx.c"),
     "avfx_weapon_impact_emit_splash_(PFAM_LIGHTNING_WATER_DROPLETS,",
     "avfx_weapon_impact_emit_splash_(PFAM_WPN_WATER_DROPLETS,",
     ("avfx-real-binding", "avfx-owner-isolation")),
]

# Mutations whose real damage is behavioural; the runtime fixture leg that
# catches each one is named so the coverage map lives in one place.
RUNTIME_ONLY = (
    ("10 colour resolution consumes an extra random value",
     "q2prox_particle_fixture -> <family> custom: "
     "'the shared random stream was consumed differently'"),
    ("14 the Dry Emission Pass is replaced by an early return",
     "q2prox_particle_fixture -> <family> off: "
     "'a disabled family perturbed the shared random stream', and every trail "
     "family's lifecycle leg"),
)


def match_newlines(text, old, new):
    """Return (old, new) rewritten to the line ending the anchor matches."""
    if old in text:
        return old, new
    crlf_old = old.replace(chr(10), chr(13) + chr(10))
    if crlf_old in text:
        return crlf_old, new.replace(chr(10), chr(13) + chr(10))
    return None, None


def sha(path_):
    with open(path_, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


def run_guard():
    r = subprocess.run([sys.executable, GUARD], capture_output=True, text=True)
    reds = set(re.findall(r"^\s*FAIL ([a-z0-9-]+):", r.stdout, re.M))
    return r.returncode, reds, r.stdout


def worktree_snapshot():
    status = subprocess.run(
        ["git", "-C", REPO, "status", "--porcelain=v1", "-z"],
        capture_output=True).stdout
    diff = subprocess.run(
        ["git", "-C", REPO, "diff", "--binary"],
        capture_output=True).stdout
    staged = subprocess.run(
        ["git", "-C", REPO, "diff", "--cached", "--binary"],
        capture_output=True).stdout
    return status, diff, staged


def main():
    rc, reds, out = run_guard()
    if rc != 0:
        print("RED DRIVER ABORTED: the contract is not GREEN before the "
              "matrix starts")
        print(out[-2000:])
        return 1
    print("baseline: contract GREEN")
    baseline_tree = worktree_snapshot()

    unrestored = []
    failures = []
    for name, file_, old, new, expect in MUTATIONS:
        original = io.open(file_, encoding="utf-8", newline="").read()
        before = hashlib.sha256(original.encode("utf-8")).hexdigest()
        if callable(old):
            mutated = old(original)
        else:
            # Some Q2PRO-X sources are CRLF and some are LF; an anchor written
            # with plain newlines must match either, and the replacement must
            # keep the endings the file already uses.
            anchor, repl = match_newlines(original, old, new)
            if anchor is None or original.count(anchor) != 1:
                mutated = None
            else:
                mutated = original.replace(anchor, repl, 1)
        if mutated is None or mutated == original:
            failures.append(f"{name}: anchor not found exactly once in "
                            f"{os.path.relpath(file_, REPO)}")
            print(f"  SKIP  {name} (stale anchor)")
            continue
        io.open(file_, "w", encoding="utf-8", newline="").write(mutated)
        try:
            rc, reds, out = run_guard()
        finally:
            io.open(file_, "w", encoding="utf-8", newline="").write(original)
            after = sha(file_)
            if after != before:
                unrestored.append(file_)

        missing = sorted(set(expect) - reds)
        if rc == 0:
            failures.append(f"{name}: the contract stayed GREEN")
            print(f"  FAIL  {name}: stayed GREEN")
        elif missing:
            failures.append(f"{name}: expected red checks not raised: "
                            f"{missing} (raised: {sorted(reds)})")
            print(f"  FAIL  {name}: {missing} not raised")
        else:
            print(f"  RED   {name} -> {sorted(set(expect) & reds)}")

    rc, reds, out = run_guard()
    if rc != 0:
        failures.append("the contract did not return to GREEN after the matrix")
        print("  FAIL  contract not GREEN after restoration")
        print(out[-2000:])
    else:
        print("restored: contract GREEN")

    final_tree = worktree_snapshot()
    if final_tree != baseline_tree:
        failures.append("the working tree differs from its pre-matrix state")
        print("  FAIL  working tree changed from the pre-matrix state")
    else:
        print("restored: original working-tree state")

    if unrestored:
        failures.append("files left mutated: " + ", ".join(unrestored))

    print()
    print("Runtime-only coverage (driven by q2prox_particle_fixture):")
    for name, leg in RUNTIME_ONLY:
        print(f"  {name}\n      caught by {leg}")

    print()
    print(f"PARTICLE FAMILY CONTROLLED RED: {len(MUTATIONS)} mutations, "
          f"{len(failures)} failures")
    for f in failures:
        print("  FAIL", f)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
