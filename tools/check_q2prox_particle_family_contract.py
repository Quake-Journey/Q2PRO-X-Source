#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Q2PRO-X 1.6 SPRGB-1 — Particle Family contract guard.

Every check here exists because a specific defect would otherwise ship
silently.  The controlled-RED twin is
tools/check_q2prox_particle_family_contract_red.py: each mutation it applies
must turn exactly the checks named below from GREEN to RED.

Run: python tools/check_q2prox_particle_family_contract.py
"""

from __future__ import annotations

import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import q2prox_particle_family_catalog as CAT  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, "src", "client")

PRODUCER_FILES = ("effects.c", "newfx.c", "tent.c")
CALLSITE_FILES = ("effects.c", "newfx.c", "tent.c", "entities.c", "ghost.c",
                  "avfx.c")

# UI ownership is architectural, not a best-effort string match.  In
# particular wildlife blood belongs beside the visual blood/surface controls;
# the optional single-player Snake combat page owns gameplay policy only.
EXPECTED_AVFX_MENUS = {
    "wildlife_blood": "q2prox_avfx_surface_materials_crawlers_environment",
    "wpn_water_droplets": "q2prox_avfx_weapon_water_particles",
    "wpn_water_warm": "q2prox_avfx_weapon_water_particles",
    "wpn_snow_dust": "q2prox_avfx_weapon_snow_impacts",
    "lightning_debris": "q2prox_avfx_lightning_discharge_particles",
    "lightning_water_droplets": "q2prox_avfx_lightning_discharge_particles",
    "meteor_snow_dust": "q2prox_avfx_meteor_particles_snow",
    "meteor_debris_warm": "q2prox_avfx_meteor_particles_debris",
    "meteor_debris_red": "q2prox_avfx_meteor_particles_debris",
    "meteor_debris_energy": "q2prox_avfx_meteor_particles_debris",
}

# Generated AVFX controls may live on a child page when placing them inline
# would exceed the real modern-menu fit budget.  These edges pin their semantic
# owner: the controls stay inside the requested feature subtree instead of
# drifting to a convenient but unrelated page.
EXPECTED_AVFX_NAVIGATION = {
    "q2prox_avfx_weapon_impacts": (
        "q2prox_avfx_weapon_water_particles",
    ),
    "q2prox_avfx_lightning_discharges": (
        "q2prox_avfx_lightning_discharge_particles",
    ),
    "q2prox_avfx_meteor_impact": (
        "q2prox_avfx_meteor_impact_particles",
    ),
    "q2prox_avfx_meteor_impact_particles": (
        "q2prox_avfx_meteor_particles_snow",
        "q2prox_avfx_meteor_particles_debris",
    ),
}

# At 5160x2160 auto scale chooses 4x, and at 1920x1080 it chooses 2x.
# Both yield a 540-logical-pixel viewport; ui.c reserves 22%, so a page must
# fit in floor(540 * 0.78) = 421 logical pixels.  menu.c uses 10 pixels for a
# normal row and 28 for a modern section header (12-pixel row + 16 padding).
AVFX_MENU_LOGICAL_HEIGHT_LIMIT = 421
AVFX_LAYOUT_PAGES = (
    "q2prox_avfx_surface_materials_crawlers_environment",
    "q2prox_avfx_weapon_impacts",
    "q2prox_avfx_weapon_water_particles",
    "q2prox_avfx_weapon_snow_impacts",
    "q2prox_avfx_lightning_settings",
    "q2prox_avfx_lightning_discharges",
    "q2prox_avfx_lightning_discharge_particles",
    "q2prox_avfx_meteor_impact",
    "q2prox_avfx_meteor_impact_particles",
    "q2prox_avfx_meteor_particles_snow",
    "q2prox_avfx_meteor_particles_debris",
)

ok_count = 0
failures = []


def read(*parts):
    with open(os.path.join(*parts), encoding="utf-8", newline="") as fh:
        return fh.read()


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def check(cond, name, detail=""):
    global ok_count
    if cond:
        ok_count += 1
    else:
        failures.append(f"{name}: {detail}")


SOURCES = {f: read(SRC, f) for f in CALLSITE_FILES}
CODE = {f: strip_comments(s) for f, s in SOURCES.items()}
MODULE = read(SRC, "q2prox_particle_family.c")
MODULE_CODE = strip_comments(MODULE)
HEADER = read(SRC, "q2prox_particle_family.h")
INC = read(SRC, "q2prox_particle_families.inc")
CVARINFO = read(SRC, "q2prox_cvar_info_particles.inc")
MENU = read(SRC, "ui", "q2pro-x.menu2")
MENU_MP = read(SRC, "ui", "q2pro-x-mp.menu2")
SURFACE_MATERIALS = read(SRC, "avfx_surface_materials.c")


# ---------------------------------------------------------------------------
# 1. Generated artifacts are current
# ---------------------------------------------------------------------------
def check_generated():
    r = subprocess.run(
        [sys.executable, os.path.join(REPO, "tools",
                                      "gen_q2prox_particle_families.py"),
         "--check-only"],
        capture_output=True, text=True)
    check(r.returncode == 0, "generated-artifacts",
          "the catalog, the .inc files, the menus, the cvar info and the "
          "Coverage Manifest disagree; regenerate with "
          "tools/gen_q2prox_particle_families.py. " + r.stdout.strip())


# ---------------------------------------------------------------------------
# 2. Catalog integrity: every RGB family carries its own Enable
# ---------------------------------------------------------------------------
def check_catalog():
    for f in CAT.FAMILIES:
        cv = CAT.cvars_for(f)
        for role in ("enable", "custom", "r", "g", "b"):
            check(f'"{cv[role]}"' in INC,
                  "family-controls",
                  f"{f['key']}: {role} cvar {cv[role]} is not in the "
                  f"generated family table")
        check(cv["enable"] in CVARINFO and cv["custom"] in CVARINFO,
              "family-cvar-info",
              f"{f['key']}: enable/custom missing from the cvar info table")
        # An RGB-exposed family without its own adjacent Enable is the exact
        # defect the PO's 2026-08-28 amendment forbids.
        check(cv["enable"].startswith("cl_particle_")
              or cv["enable"].startswith("cl_avfx_particle_"),
              "family-enable-prefix",
              f"{f['key']}: enable cvar has an unexpected prefix")

    keys = [f["key"] for f in CAT.FAMILIES]
    check(len(set(keys)) == len(keys), "family-keys-unique",
          "two families share one key")

    actual_avfx_menus = {f["key"]: f.get("avfx_menu")
                         for f in CAT.AVFX_FAMILIES}
    check(actual_avfx_menus == EXPECTED_AVFX_MENUS,
          "avfx-menu-ownership",
          "AVFX particle controls are assigned to the wrong visual owner: "
          f"expected {EXPECTED_AVFX_MENUS}, got {actual_avfx_menus}")


# ---------------------------------------------------------------------------
# 3. Ownership: cvar flags decide the persistence domain
# ---------------------------------------------------------------------------
def check_ownership():
    check("#define PFAM_STANDARD_FLAGS  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)"
          in MODULE, "standard-flags",
          "standard families must register with "
          "CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL")
    check("#define PFAM_AVFX_FLAGS      (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)"
          in MODULE, "avfx-flags",
          "AVFX families must register with "
          "CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL")
    check(re.search(r"int flags = \(d->owner == PFAM_OWNER_AVFX\)\s*\?"
                    r"\s*PFAM_AVFX_FLAGS\s*:\s*PFAM_STANDARD_FLAGS;",
                    MODULE_CODE) is not None,
          "flag-selection",
          "the registration must select the flags from the family OWNER, not "
          "from a name or a page")
    check(re.search(r'Cvar_Get\("cl_particle_rgb_enable",\s*"1",\s*'
                    r'PFAM_STANDARD_FLAGS\)', MODULE_CODE) is not None,
          "master-flags",
          "the colour master must be a global Q2PRO-X setting")

    # The ordinary AVFX preset writer owns names by prefix; a standard family
    # must never match it, and every AVFX family must.
    for f in CAT.STANDARD_FAMILIES:
        for name in CAT.cvars_for(f).values():
            check(not name.startswith("cl_avfx"),
                  "standard-not-in-avfx-presets",
                  f"{name} would be captured by the ordinary AVFX preset "
                  f"writer (prefix cl_avfx_)")
    for f in CAT.AVFX_FAMILIES:
        for name in CAT.cvars_for(f).values():
            check(name.startswith("cl_avfx_"),
                  "avfx-in-avfx-presets",
                  f"{name} is not captured by the ordinary AVFX preset writer")
            check(not name.startswith("cl_avfx_contact"),
                  "avfx-not-in-contact-presets",
                  f"{name} would be captured by the Player Contact registry")

    contact_registry = read(SRC, "avfx_contact_preset_data.inc")
    for f in CAT.FAMILIES:
        for name in CAT.cvars_for(f).values():
            check(name not in contact_registry,
                  "not-in-contact-registry",
                  f"{name} appears in the Player Contact preset registry")


# ---------------------------------------------------------------------------
# 4. The seam: no raw colour writes, no renderer-wide tint
# ---------------------------------------------------------------------------
def check_seam():
    for f in PRODUCER_FILES:
        raw = re.findall(r"\bp->color\s*=", CODE[f])
        check(not raw, "no-raw-colour-write",
              f"{f}: {len(raw)} producer(s) still assign p->color directly "
              f"instead of going through the family colour seam")
        raw_rgba = re.findall(r"\bp->rgba\s*=", CODE[f])
        check(not raw_rgba, "no-raw-rgba-write",
              f"{f}: {len(raw_rgba)} producer(s) still assign p->rgba directly")

    check("CL_ParticleFamily_ScopeEmits()" in CODE["effects.c"],
          "alloc-gate",
          "CL_AllocParticle must consult the family gate")
    check("return CL_ParticleFamily_DryAlloc();" in CODE["effects.c"],
          "dry-pass",
          "a suppressed family must take the Dry Emission Pass, not an early "
          "return")
    check("s_free_particle_count--" in CODE["effects.c"]
          and "s_free_particle_count++" in CODE["effects.c"],
          "free-count",
          "the free-list length must be maintained by allocation and free "
          "events; the Dry Emission Pass depends on it")

    # The dry particle must never enter the live list or the renderer.
    dry = re.search(r"cparticle_t \*CL_ParticleFamily_DryAlloc\(void\)\s*\{"
                    r"(.*?)\n\}", MODULE_CODE, re.S)
    check(dry is not None, "dry-alloc-present", "DryAlloc is missing")
    if dry:
        body = dry.group(1)
        check("active_particles" not in body and "V_AddParticle" not in body,
              "dry-alloc-isolated",
              "the Dry Emission Pass particle must never reach the active list "
              "or the renderer")

    # No renderer-wide tint anywhere.
    for root, _dirs, files in os.walk(os.path.join(REPO, "src", "refresh")):
        for name in files:
            if not name.endswith((".c", ".h")):
                continue
            body = strip_comments(read(root, name))
            check("CL_ParticleFamily" not in body, "no-renderer-policy",
                  f"src/refresh/{name} references the particle family policy; "
                  f"the seam is producer time, never render time")
            # images.c IS the palette loader; anyone else writing the table
            # would be a renderer-wide recolour.
            if name != "images.c":
                check(not re.search(r"d_8to24table\s*\[[^\]]*\]\s*=", body),
                      "no-palette-rewrite",
                      f"src/refresh/{name} writes into d_8to24table; a "
                      f"renderer-wide palette recolour is forbidden")


# ---------------------------------------------------------------------------
# 5. Complete classification of every stock allocation site
# ---------------------------------------------------------------------------
def split_functions(code):
    """Yield (name, body) for every top-level C function in `code`."""
    out = []
    for m in re.finditer(r"\n[A-Za-z_][\w \*]*?\b(\w+)\s*\([^;{]*?\)\s*\n?\{",
                         code):
        start = m.end() - 1
        depth = 0
        i = start
        while i < len(code):
            if code[i] == "{":
                depth += 1
            elif code[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        out.append((m.group(1), code[start:i + 1]))
    return out


def check_classification():
    for f in PRODUCER_FILES:
        for name, body in split_functions(CODE[f]):
            if "CL_AllocParticle()" not in body:
                continue
            has_scope = ("CL_ParticleFamily_Begin(" in body
                         or "CL_ParticleFamily_BeginPair(" in body)
            check(has_scope, "producer-scope",
                  f"{f}:{name} allocates particles without opening a family "
                  f"scope, so its emission is unclassified")
            if has_scope:
                opens = (body.count("CL_ParticleFamily_Begin(")
                         + body.count("CL_ParticleFamily_BeginPair("))
                closes = body.count("CL_ParticleFamily_End()")
                check(closes >= 1 and closes <= opens + 1,
                      "producer-scope-balance",
                      f"{f}:{name} opens {opens} scope(s) and closes {closes}")

    # Every PFAM_ symbol used in the client must exist in the catalog, and
    # every catalog family must actually be consumed by production code.
    known = {CAT.enum_name(f["key"]) for f in CAT.FAMILIES}
    known |= {"PFAM_EXCLUDED_DEBUG_TRAIL", "PFAM_CATALOG_COUNT", "PFAM_COUNT",
              "PFAM_OWNER_STANDARD", "PFAM_OWNER_AVFX",
              "PFAM_OWNER_AVFX_CONTACT", "PFAM_OWNER_EXCLUDED",
              "PFAM_STANDARD_FLAGS", "PFAM_AVFX_FLAGS"}
    used = set()
    for f in CALLSITE_FILES:
        used |= set(re.findall(r"\bPFAM_[A-Z0-9_]+\b", CODE[f]))
    unknown = used - known
    check(not unknown, "no-unknown-family",
          f"the client uses families that are not in the catalog: "
          f"{sorted(unknown)}")

    consumers = "\n".join(CODE[f] for f in CALLSITE_FILES)
    fixture = strip_comments(read(SRC, "q2prox_particle_fixture.c"))
    for f in CAT.FAMILIES:
        e = CAT.enum_name(f["key"])
        check(e in consumers or e in fixture, "family-consumed",
              f"{f['key']} is declared in the catalog but no production "
              f"callsite or fixture case uses it")


# ---------------------------------------------------------------------------
# 5b. Exact ordinary-AVFX producer ownership
# ---------------------------------------------------------------------------
def check_avfx_real_bindings():
    """Pin every AVFX family to the production function that owns it.

    The generic fixture can prove policy and renderer behaviour, but calling a
    stock producer synthetically cannot catch a real AVFX effect passing the
    wrong family.  These assertions cover that missing half of the path.
    """
    funcs = dict(split_functions(CODE["avfx.c"]))

    def body(name):
        result = funcs.get(name)
        check(result is not None, "avfx-real-producer",
              f"src/client/avfx.c:{name} is missing")
        return result or ""

    wildlife = body("avfx_wildlife_events_update_")
    check(wildlife.count("CL_ParticleEffect(PFAM_WILDLIFE_BLOOD") == 3,
          "avfx-real-binding",
          "wildlife wound/death/strike bursts are not all wildlife_blood")

    weapon_water = "\n".join(body(name) for name in (
        "avfx_weapon_impact_blaster_", "avfx_weapon_impact_hyperblaster_",
        "avfx_weapon_impact_rail_", "avfx_weapon_impact_handgrenade_",
        "avfx_weapon_impact_grenadelauncher_", "avfx_weapon_impact_rocket_",
    ))
    check("PFAM_WPN_WATER_DROPLETS" in weapon_water,
          "avfx-real-binding", "weapon blue-water producers lost their family")
    check("PFAM_LIGHTNING_WATER_DROPLETS" not in weapon_water,
          "avfx-owner-isolation",
          "a weapon-water producer uses the lightning-water family")

    weapon_warm = "\n".join(body(name) for name in (
        "avfx_weapon_impact_mg_", "avfx_weapon_impact_cg_",
        "avfx_weapon_impact_shotgun_", "avfx_weapon_impact_ssg_",
        "avfx_weapon_impact_rail_", "avfx_weapon_impact_handgrenade_",
        "avfx_weapon_impact_grenadelauncher_", "avfx_weapon_impact_rocket_",
        "avfx_weapon_impact_bfg_",
    ))
    check("PFAM_WPN_WATER_WARM" in weapon_warm,
          "avfx-real-binding", "weapon warm-water producers lost their family")

    weapon_snow = "\n".join(body(name) for name in (
        "avfx_weapon_impact_snow_blaster_",
        "avfx_weapon_impact_snow_hyperblaster_",
        "avfx_weapon_impact_snow_mg_", "avfx_weapon_impact_snow_cg_",
        "avfx_weapon_impact_snow_shotgun_", "avfx_weapon_impact_snow_ssg_",
        "avfx_weapon_impact_snow_rail_",
        "avfx_weapon_impact_snow_handgrenade_",
        "avfx_weapon_impact_snow_grenadelauncher_",
        "avfx_weapon_impact_snow_rocket_", "avfx_weapon_impact_snow_bfg_",
    ))
    check("PFAM_WPN_SNOW_DUST" in weapon_snow,
          "avfx-real-binding", "weapon snow producers lost their family")

    storm = body("avfx_storm_tick")
    check("CL_ExplosionParticles(PFAM_LIGHTNING_DEBRIS" in storm,
          "avfx-real-binding", "lightning ground debris lost its family")

    lightning_water = body("q2prox_lightning_water_react_at")
    check("PFAM_LIGHTNING_WATER_DROPLETS" in lightning_water,
          "avfx-real-binding",
          "lightning-on-water does not use its dedicated droplet family")
    check("PFAM_WPN_WATER_DROPLETS" not in lightning_water,
          "avfx-owner-isolation",
          "lightning-on-water still consumes weapon-water controls")

    meteor_snow = body("avfx_meteor_impact_emit_snow_crater_")
    check(meteor_snow.count("PFAM_METEOR_SNOW_DUST") == 2,
          "avfx-real-binding",
          "meteor snow crater and radial dust are not both meteor_snow_dust")

    meteor_impact = body("avfx_meteor_impact_fire_")
    check("CL_ParticleEffect(PFAM_METEOR_DEBRIS_WARM" in meteor_impact,
          "avfx-real-binding", "meteor primary burst lost meteor_debris_warm")
    check("PFAM_METEOR_DEBRIS_RED" in meteor_impact
          and "PFAM_METEOR_DEBRIS_ENERGY" in meteor_impact,
          "avfx-real-binding",
          "meteor radial red/energy debris ownership is incomplete")


# ---------------------------------------------------------------------------
# 6. Owner-domain isolation at the real callsites
# ---------------------------------------------------------------------------
def check_domains():
    # An AVFX callsite may never pass a STANDARD family, and vice versa.
    std = {CAT.enum_name(f["key"]) for f in CAT.STANDARD_FAMILIES}
    avfx = {CAT.enum_name(f["key"]) for f in CAT.AVFX_FAMILIES}

    used_in_avfx = set(re.findall(r"\bPFAM_[A-Z0-9_]+\b", CODE["avfx.c"]))
    leaked = used_in_avfx & std
    check(not leaked, "avfx-uses-standard-family",
          f"src/client/avfx.c passes standard families {sorted(leaked)}; an "
          f"AVFX effect that reuses a stock producer must stay AVFX-owned")

    for f in ("effects.c", "newfx.c", "entities.c", "ghost.c"):
        used = set(re.findall(r"\bPFAM_[A-Z0-9_]+\b", CODE[f]))
        leaked = used & avfx
        check(not leaked, "standard-uses-avfx-family",
              f"src/client/{f} passes AVFX families {sorted(leaked)}")

    # tent.c owns both the standard temp entities AND the Contact stock replay;
    # it must never pass an AVFX family.
    leaked = set(re.findall(r"\bPFAM_[A-Z0-9_]+\b", CODE["tent.c"])) & avfx
    check(not leaked, "tent-uses-avfx-family",
          f"src/client/tent.c passes AVFX families {sorted(leaked)}")

    # The Player Contact layer must not call a stock producer at all.
    for name in ("avfx_contact.c", "avfx_contact_core.c"):
        path = os.path.join(SRC, name)
        if not os.path.exists(path):
            continue
        body = strip_comments(read(SRC, name))
        for producer in ("CL_ParticleEffect", "CL_ExplosionParticles",
                         "CL_AllocParticle", "CL_BlasterParticles",
                         "CL_ParticleSteamEffect", "CL_ParticleSmokeEffect",
                         "CL_DiminishingTrail"):
            check(producer + "(" not in body, "contact-no-stock-producer",
                  f"src/client/{name} calls the stock producer {producer}; "
                  f"Contact colour must stay in the Contact domain")

    # The Contact-declined replay is the ORDINARY stock visual, so it resolves
    # to the standard blood families - never to a Contact colour.
    replay = re.search(r"void CL_Contact_EmitStockBlood\(.*?\n\}",
                       CODE["tent.c"], re.S)
    check(replay is not None, "contact-replay-present",
          "CL_Contact_EmitStockBlood is missing")
    if replay:
        body = replay.group(0)
        check("PFAM_BLOOD_HEAVY" in body, "contact-replay-standard",
              "the Contact-declined gib replay must resolve to the standard "
              "heavy-blood family")
        check("CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_BLOOD" in body,
              "contact-replay-ordinary-path",
              "the Contact-declined replay must go through the ordinary "
              "own-hit visual helper")
        check("cl_avfx_contact" not in body, "contact-replay-not-contact-rgb",
              "the Contact-declined replay must not read Contact colours")


# ---------------------------------------------------------------------------
# 7. Precedence: the colour master never touches visibility
# ---------------------------------------------------------------------------
def check_precedence():
    resolve = re.search(r"particle_family_policy_t CL_ParticleFamily_Resolve"
                        r"\(.*?\n\}", MODULE_CODE, re.S)
    check(resolve is not None, "resolve-present", "Resolve is missing")
    if not resolve:
        return
    body = resolve.group(0)
    emits = re.findall(r"out\.emit\s*=\s*([^;]+);", body)
    check(emits and not any("pfam_rgb_master" in e for e in emits),
          "master-not-visibility",
          "the colour master must never take part in the emission decision")
    customs = re.findall(r"out\.custom\s*=\s*([^;]+);", body)
    check(any("master_ok" in c or "pfam_rgb_master" in c for c in customs),
          "master-gates-custom",
          "the colour master must gate custom colour")
    # PO/Codex 2026-08-30: the Standard colour master must be qualified by the
    # family OWNER.  Without that qualification a global standard setting - and
    # q2prox_particle_reset all, which resets it - changes AVFX rendering.
    check(re.search(r"master_ok\s*=\s*\(d->owner\s*!=\s*PFAM_OWNER_STANDARD\)"
                    r"\s*\|\|\s*\(pfam_rgb_master\s*&&\s*"
                    r"pfam_rgb_master->integer\)", body) is not None,
          "master-scoped-to-standard",
          "the standard colour master is not qualified by PFAM_OWNER_STANDARD, "
          "so it reaches ordinary-AVFX families too")
    check(any("c->enable" in e for e in emits), "enable-gates-emit",
          "the per-family Enable must decide emission")


# ---------------------------------------------------------------------------
# 8. No per-particle cvar work
# ---------------------------------------------------------------------------
def check_hot_path():
    for f in PRODUCER_FILES:
        for name, body in split_functions(CODE[f]):
            if "CL_ParticleFamily_SetColor" not in body:
                continue
            for banned in ("Cvar_FindVar(", "Cvar_Get(", "Q_snprintf(",
                           "Z_Malloc(", "strtof(", "atof("):
                check(banned not in body, "no-per-particle-cvar-work",
                      f"{f}:{name} does {banned} inside an emission body")

    setcolor = re.search(r"void CL_ParticleFamily_SetColor\(.*?\n\}",
                         MODULE_CODE, re.S)
    check(setcolor is not None, "setcolor-present", "SetColor is missing")
    if setcolor:
        body = setcolor.group(0)
        for banned in ("Cvar_", "Q_snprintf", "Z_Malloc", "strcmp"):
            check(banned not in body, "setcolor-hot-path",
                  f"the colour seam calls {banned} per particle")
        # Colour resolution may not draw from the shared client random stream:
        # one extra draw would move every later sibling family, ricochet sound
        # and spark choice.
        for banned in ("Q_rand", "frand", "crand"):
            check(banned not in body, "setcolor-no-rng",
                  f"the colour seam consumes the random stream via {banned}")
    apply_custom = re.search(r"static void pfam_apply_custom\(.*?\n\}",
                             MODULE_CODE, re.S)
    if apply_custom:
        for banned in ("Q_rand", "frand", "crand"):
            check(banned not in apply_custom.group(0), "custom-no-rng",
                  f"custom colour resolution consumes the random stream via "
                  f"{banned}")


# ---------------------------------------------------------------------------
# 9. Random-stream neutrality is structural, not hoped for
# ---------------------------------------------------------------------------
def check_rng():
    alloc = re.search(r"cparticle_t \*CL_AllocParticle\(void\)\s*\{.*?\n\}",
                      CODE["effects.c"], re.S)
    check(alloc is not None, "alloc-present", "CL_AllocParticle is missing")
    if alloc:
        body = alloc.group(0)
        check("Q_rand" not in body and "frand" not in body
              and "crand" not in body,
              "alloc-no-rng",
              "the allocator must not consume the random stream; the producer "
              "body does, identically in both the live and the dry pass")
    for f in PRODUCER_FILES:
        for name, body in split_functions(CODE[f]):
            if "CL_ParticleFamily_Begin" not in body:
                continue
            # An emission that returns early on a disabled family would skip
            # the producer's own random draws.
            check(not re.search(r"CL_ParticleFamily_Begin\w*\([^;]*\);\s*"
                                r"if\s*\(!?\s*\w*[Ee]mit", body),
                  "no-early-return-on-off",
                  f"{f}:{name} appears to short-circuit a disabled family "
                  f"instead of running the Dry Emission Pass")


# ---------------------------------------------------------------------------
# 10. Menu placement, mirrors and completeness
# ---------------------------------------------------------------------------
MENU_ROW_COMMANDS = (
    "action", "bind", "blank", "field", "pairs", "range", "strings",
    "toggle", "values",
)


def scripted_menu_body(text, menu_id):
    match = re.search(rf"^begin {re.escape(menu_id)}\r?$"
                      rf"(?P<body>.*?)^end\r?$", text, re.M | re.S)
    return match.group("body") if match else None


def scripted_menu_logical_height(body):
    height = 0
    for line in body.splitlines():
        row = line.strip()
        if row.startswith("section "):
            height += 28
        elif any(row == cmd or row.startswith(cmd + " ")
                 for cmd in MENU_ROW_COMMANDS):
            height += 10
    return height


def static_void_body(text, name):
    match = re.search(rf"^static void {re.escape(name)}\(void\)\r?$"
                      rf"\s*^\{{\r?$"
                      rf"(?P<body>.*?)^\}}\r?$", text, re.M | re.S)
    return match.group("body") if match else None


def check_menu():
    check(MENU.count("pushmenu q2prox_particle_colors") >= 1,
          "menu-entry-present", "the Standard particles entry is missing")

    # The hub owns exactly ONE correctly scoped colour-master widget, and no
    # AVFX page may expose it: the master is Standard-only.
    hub_block = re.search(r"begin q2prox_particle_colors\n(.*?)\nend\n",
                          MENU, re.S)
    check(hub_block is not None, "menu-hub-present",
          "the Standard particles hub is missing")
    if hub_block:
        body = hub_block.group(1)
        rows = [l for l in body.split("\n")
                if re.search(r"\bcl_particle_rgb_enable\b", l)]
        check(len(rows) == 1, "menu-master-widget",
              f"the hub must expose exactly one colour-master widget, found "
              f"{len(rows)}")
        if len(rows) == 1:
            check(rows[0].lstrip().startswith("toggle "), "menu-master-widget",
                  "the colour master must be a live toggle row")
            check("STANDARD" in rows[0] and "AVFX" in rows[0],
                  "menu-master-scope-text",
                  "the colour-master row must say it affects standard families "
                  "only and never AVFX")
    others = [l for l in MENU.split("\n")
              if re.search(r"\bcl_particle_rgb_enable\b", l)]
    check(len(others) == 1, "menu-master-unique",
          f"cl_particle_rgb_enable appears on {len(others)} menu rows; it "
          f"belongs to the Standard hub alone")

    lines = MENU.split("\n")
    try:
        adv = lines.index("begin g_advanced")
    except ValueError:
        check(False, "menu-g-advanced", "g_advanced is missing")
        return
    end = next(i for i in range(adv, len(lines)) if lines[i] == "end")
    block = lines[adv:end]
    idx_move = [i for i, l in enumerate(block)
                if "pushmenu q2prox_movement" in l]
    idx_entry = [i for i, l in enumerate(block)
                 if "pushmenu q2prox_particle_colors" in l]
    idx_video = [i for i, l in enumerate(block)
                 if 'section --name-ru "Видео и звук" "Video & Sound"' in l]
    check(len(idx_move) == 1 and len(idx_entry) == 1 and len(idx_video) == 1,
          "menu-anchors",
          "g_advanced must carry exactly one Movement row, one Standard "
          "particles row and one Video & Sound section")
    if len(idx_move) == 1 and len(idx_entry) == 1 and len(idx_video) == 1:
        check(idx_move[0] < idx_entry[0] < idx_video[0],
              "menu-entry-position",
              "the Standard particles entry must sit immediately after "
              "Movement & player and strictly before the Video & Sound "
              "section, exactly where the PO's screenshot points")

    for f in CAT.STANDARD_FAMILIES:
        page = f"begin q2prox_pfx_f_{f['key']}"
        check(page in MENU, "menu-family-page",
              f"{f['key']} has no family page")
        cv = CAT.cvars_for(f)
        for role in ("enable", "custom", "r", "g", "b"):
            check(re.search(rf"\b{re.escape(cv[role])}\b", MENU) is not None,
                  "menu-family-row",
                  f"{f['key']}: {cv[role]} has no menu row")

    for f in CAT.AVFX_FAMILIES:
        cv = CAT.cvars_for(f)
        owner_block = re.search(rf"begin {re.escape(f['avfx_menu'])}\n(.*?)\nend",
                                MENU, re.S)
        check(owner_block is not None, "menu-avfx-page",
              f"{f['key']}: owning AVFX page {f['avfx_menu']} not found")
        if owner_block:
            body = owner_block.group(1)
            for role in ("enable", "custom", "r", "g", "b"):
                check(cv[role] in body, "menu-avfx-row",
                      f"{f['key']}: {cv[role]} is not on its owning AVFX page "
                      f"{f['avfx_menu']}")
                check(len(re.findall(rf"\b{re.escape(cv[role])}\b", MENU)) == 1,
                      "menu-avfx-row-unique",
                      f"{f['key']}: {cv[role]} must occur on exactly one "
                      "single-player menu row")
                check(len(re.findall(rf"\b{re.escape(cv[role])}\b", MENU_MP)) == 1,
                      "menu-avfx-row-mp-unique",
                      f"{f['key']}: {cv[role]} must occur on exactly one "
                      "multiplayer-profile menu row")
        # ...and never in the standard hub tree.
        hub = re.search(r"// >>> GENERATED q2prox standard particles menu.*?"
                        r"// <<< GENERATED q2prox standard particles menu",
                        MENU, re.S)
        if hub:
            check(cv["enable"] not in hub.group(0), "menu-avfx-not-in-hub",
                  f"{f['key']} appears in the Standard particles hub")

        reset_command = f'q2prox_particle_reset avfx {f["key"]}'
        check(owner_block is not None and re.search(
                  rf'"{re.escape(reset_command)}"', owner_block.group(1))
              is not None,
              "menu-avfx-family-reset",
              f"{f['key']}: owning page {f['avfx_menu']} has no exact family "
              "reset action")

    # Two families intentionally remain inline because their real logical
    # heights fit.  Their surrounding broad reset buttons must reset the five
    # generated controls too; otherwise "reset shown settings" is false.
    inline_reset_contract = (
        ("wildlife_blood", SURFACE_MATERIALS, "sm_reset_crawlers"),
        ("wpn_snow_dust", SOURCES["avfx.c"],
         "avfx_defaults_weapon_snow_impacts_f"),
    )
    by_key = {f["key"]: f for f in CAT.AVFX_FAMILIES}
    for key, source, function in inline_reset_contract:
        body = static_void_body(source, function)
        check(body is not None, "menu-avfx-inline-reset",
              f"reset function {function} for {key} is missing")
        if body is None:
            continue
        for cvar in CAT.cvars_for(by_key[key]).values():
            check(cvar in body, "menu-avfx-inline-reset",
                  f"{function} does not reset shown control {cvar}")

    # Child pages are not generic storage: each one must be reachable exactly
    # once from the semantic AVFX owner selected by the PO.  Pin this in both
    # guided profiles so a later regeneration cannot strand a page.
    for text, profile in ((MENU, "standard"), (MENU_MP, "multiplayer")):
        for parent, children in EXPECTED_AVFX_NAVIGATION.items():
            body = scripted_menu_body(text, parent)
            check(body is not None, "menu-avfx-navigation",
                  f"{profile}: parent page {parent} is missing")
            if body is None:
                continue
            for child in children:
                count = len(re.findall(rf"\bpushmenu {re.escape(child)}\b",
                                       body))
                check(count == 1, "menu-avfx-navigation",
                      f"{profile}: {parent} must link to {child} exactly once, "
                      f"found {count}")
                check(scripted_menu_body(text, child) is not None,
                      "menu-avfx-navigation",
                      f"{profile}: linked child page {child} is missing")

        # Match the real modern autoscale budget instead of guessing from a
        # screenshot.  This catches the exact regression where generated RGB
        # blocks made Water 546px and Meteor 842px tall in a 421px viewport.
        for page in AVFX_LAYOUT_PAGES:
            body = scripted_menu_body(text, page)
            check(body is not None, "menu-avfx-layout-budget",
                  f"{profile}: budgeted AVFX page {page} is missing")
            if body is not None:
                height = scripted_menu_logical_height(body)
                check(height <= AVFX_MENU_LOGICAL_HEIGHT_LIMIT,
                      "menu-avfx-layout-budget",
                      f"{profile}: {page} is {height} logical pixels; limit "
                      f"is {AVFX_MENU_LOGICAL_HEIGHT_LIMIT}")

    # The multiplayer profile must carry the identical generated subtree.
    for marker in ("standard particles entry", "standard particles menu"):
        a = re.search(rf"// >>> GENERATED q2prox {marker}.*?"
                      rf"// <<< GENERATED q2prox {marker}", MENU, re.S)
        b = re.search(rf"// >>> GENERATED q2prox {marker}.*?"
                      rf"// <<< GENERATED q2prox {marker}", MENU_MP, re.S)
        check(a is not None and b is not None
              and a.group(0) == b.group(0), "menu-mirror",
              f"the '{marker}' region differs between q2pro-x.menu2 and "
              f"q2pro-x-mp.menu2")

    banned = ("phase", "reserved", "зарезерв", "todo", "placeholder",
              "заглушк", "не работ", "coming soon")
    hub = re.search(r"// >>> GENERATED q2prox standard particles menu.*?"
                    r"// <<< GENERATED q2prox standard particles menu",
                    MENU, re.S)
    region = (hub.group(0) if hub else "") + CVARINFO
    low = region.lower()
    for word in banned:
        check(word not in low, "no-unfinished-wording",
              f"the generated menu or cvar info contains the banned word "
              f"'{word}'")

    for line in MENU.split("\n"):
        check(len(line.encode("utf-8")) <= 1023, "menu-line-length",
              f"a menu line exceeds the 1023-byte runtime limit: "
              f"{line[:60]}...")
        if len(line.encode("utf-8")) > 1023:
            break


# ---------------------------------------------------------------------------
# 11. Rail compatibility bridge
# ---------------------------------------------------------------------------
def check_rail():
    check("CL_ParticleFamily_RailSpiralLegacyChanged(&railspiral_color);"
          in CODE["tent.c"], "rail-legacy-to-sliders",
          "a change to cl_railspiral_color must reach the family sliders")
    check("pfam_rail_push_to_legacy" in MODULE_CODE
          and "changed = pfam_rail_slider_changed" in MODULE_CODE,
          "rail-sliders-to-legacy",
          "a change to the family sliders must reach cl_railspiral_color")
    check("pfam_rail_bridging" in MODULE_CODE, "rail-loop-guard",
          "the rail bridge must be protected against a callback loop")
    check("FROM_CONSOLE" in MODULE_CODE, "rail-persist",
          "the rail bridge must persist the authoritative legacy value")
    check("CL_ParticleFamily_SetColorRGBA(p, railspiral_color);"
          in CODE["tent.c"], "rail-modern-through-seam",
          "the modern rail spiral must resolve its colour through the family "
          "seam")
    check("CL_ParticleFamily_Begin(PFAM_RAIL_CLASSIC_SPIRAL)"
          in CODE["effects.c"]
          and "CL_ParticleFamily_Begin(PFAM_RAIL_CLASSIC_CORE)"
          in CODE["effects.c"], "rail-classic-families",
          "the classic rail spiral and core must be separate families")
    # The modern rail CORE is a laser, not a particle: it gets no fake gate.
    check(not re.search(r"CL_RailCore\(void\)\s*\{[^}]*CL_ParticleFamily",
                        CODE["tent.c"], re.S), "rail-core-not-a-particle",
          "the modern rail core is a laser_t and must not gain a particle gate")


# ---------------------------------------------------------------------------
# 12. Composite events keep independent sub-families
# ---------------------------------------------------------------------------
def check_composite():
    dt = re.search(r"void CL_DiminishingTrail\(.*?\n\}", CODE["effects.c"],
                   re.S)
    check(dt is not None, "diminishing-present",
          "CL_DiminishingTrail is missing")
    if dt:
        body = dt.group(0)
        check("CL_ParticleFamily_BeginPair(" in body, "composite-pair",
              "the rocket trail must resolve its smoke and fire families as an "
              "independent pair")
        check(body.count("CL_ParticleFamily_Use(") >= 2, "composite-select",
              "the rocket trail must select between its two sub-families per "
              "sub-emission")
        check("pfam_diminishing_trail_[type]" in body, "composite-typed",
              "the trail family must follow the diminishing-trail TYPE, not a "
              "palette byte")


# ---------------------------------------------------------------------------
# 13. The broad and legacy gates keep their historical meaning, and a predicted
#     event resolves to the same family as its server twin
# ---------------------------------------------------------------------------
def check_legacy_precedence():
    tent = CODE["tent.c"]
    ent = CODE["entities.c"]

    # Every legacy cl_disable_particles bit still guards its own producer call,
    # ABOVE the family seam: a broad gate that says no must keep winning.
    legacy = [
        ("NOPART_GRENADE_EXPLOSION", tent, "CL_ExplosionParticles(PFAM_EXPLOSION_GRENADE"),
        ("NOPART_ROCKET_EXPLOSION", tent, "CL_ExplosionParticles(PFAM_EXPLOSION_ROCKET"),
        ("NOPART_ROCKET_TRAIL", ent, "CL_DiminishingTrail(cent, ent.origin, DT_ROCKET)"),
        ("NOPART_GRENADE_TRAIL", ent, "CL_DiminishingTrail(cent, ent.origin, DT_GRENADE)"),
        ("NOPART_BLASTER_TRAIL", ent, "CL_BlasterTrail(cent, ent.origin)"),
    ]
    for bit, body, call in legacy:
        idx_bit = [m.start() for m in re.finditer(re.escape(bit), body)]
        idx_call = [m.start() for m in re.finditer(re.escape(call), body)]
        check(bool(idx_bit) and bool(idx_call), "legacy-gate-present",
              f"{bit} or its guarded producer call disappeared")
        if idx_bit and idx_call:
            check(any(b < c and c - b < 400 for b in idx_bit for c in idx_call),
                  "legacy-gate-above-seam",
                  f"{bit} no longer guards its producer call from above")

    check("NOPART_BLOOD" in tent, "legacy-blood-gate",
          "the legacy blood bit no longer participates in the TE_BLOOD gate")
    check("cl_own_blood" in CODE["tent.c"] or "cl_own_blood" in CODE["effects.c"]
          or "WFX_Visible" in tent, "source-gate-present",
          "the source-specific gates disappeared from the blood path")


def check_prediction_parity():
    """A predicted local event and its server twin must resolve to the SAME
    family, or the same shot changes colour depending on the route."""
    pairs = [
        ("flesh hit", "PFAM_BLOOD_RED", "ghost.c", "tent.c"),
        ("bullet wall puff", "PFAM_GUN_PUFF", "ghost.c", "tent.c"),
    ]
    for what, fam, a, b in pairs:
        check(fam in CODE[a], "prediction-parity",
              f"{what}: {fam} is not used on the predicted side ({a})")
        check(fam in CODE[b], "prediction-parity",
              f"{what}: {fam} is not used on the server side ({b})")

    # The predicted rocket trail goes through the SAME typed producer, so its
    # family follows the trail type rather than a second classification.
    check("CL_DiminishingTrail(&trail_shim, g->origin, DT_ROCKET)"
          in CODE["ghost.c"], "prediction-parity",
          "the predicted rocket trail no longer uses the typed producer")
    # The predicted hyperblaster impact shares the blaster impact producer.
    check("CL_BlasterParticles(pos, normal)" in CODE["tent.c"],
          "prediction-parity",
          "the predicted hyperblaster impact no longer shares the blaster "
          "impact producer")


def main():
    check_generated()
    check_catalog()
    check_ownership()
    check_seam()
    check_classification()
    check_avfx_real_bindings()
    check_domains()
    check_precedence()
    check_hot_path()
    check_rng()
    check_menu()
    check_rail()
    check_composite()
    check_legacy_precedence()
    check_prediction_parity()

    print(f"Q2PRO-X particle family contract: {ok_count} checks")
    if failures:
        for f in failures:
            print(f"  FAIL {f}")
        print(f"PARTICLE FAMILY CONTRACT: RED ({len(failures)} failures)")
        return 1
    print("PARTICLE FAMILY CONTRACT: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
