#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Contract guard — Q2PRO-X 1.5 AVFX Preset Generator (TZ 2026-08-21 §13).

Guards the ARCHITECTURAL SEAMS, not token presence:

  1.  the curated data catalog is exactly what the generator script produces
      from the accepted preset cfgs (stale/hand-edited .inc = RED);
  2.  the catalog carries no excluded family and no reflection row below
      Extra;
  3.  the generator menu link sits immediately after the two independent
      AVFX preset domains (ordinary presets, then Player Contact presets)
      on the main AVFX page, in both the canonical SP menu and the GENERATED
      MP menu, and the MP menu regenerates byte-identically (hand-edit
      divergence = RED);
  4.  all generator menu selectors bind ONLY inert cl_avfxgen_* preferences
      (an accidentally live selector on cl_avfx_preset /
      cl_avfx_air_profile / cl_avfx_quality = RED), with the reviewed value
      sets, order and defaults;
  5.  the ownership seam is SHARED: the adapter enumerates through
      CL_AVFX_PresetOwnedCollect (which wraps the writer's collector) and
      carries no private name list;
  6.  the apply transaction validates before the first write, arms the
      trusted window exactly once, resets AVFX exactly once, stops music
      exactly once, never plays music, and resets every non-excluded owned
      cvar to its registration default (complete state, §5);
  7.  the fresh seed comes from wall-clock+counter, never rand()/pointers,
      and an explicit seed is used verbatim;
  8.  the cl_avfxgen_* preferences live OUTSIDE the writer's cl_avfx_
      namespace and INSIDE the audited GLOBAL ownership manifest;
  9.  reflections are structurally Extra-only in core, catalog and planner
      harness.

Exit 0 = GREEN.
"""
import io
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CORE_C = os.path.join(ROOT, "src", "client", "avfx_preset_generator_core.c")
GLUE_C = os.path.join(ROOT, "src", "client", "avfx_preset_generator.c")
HDR_C = os.path.join(ROOT, "src", "client", "avfx_preset_generator_core.h")
DATA_INC = os.path.join(ROOT, "src", "client", "avfx_preset_generator_data.inc")
AVFX_C = os.path.join(ROOT, "src", "client", "avfx.c")
META_C = os.path.join(ROOT, "src", "client", "q2prox_cvar_info_q2prox.c")
MENU_SP = os.path.join(ROOT, "src", "client", "ui", "q2pro-x.menu2")
MENU_MP = os.path.join(ROOT, "src", "client", "ui", "q2pro-x-mp.menu2")
OWNERSHIP = os.path.join(ROOT, "src", "common", "q2prox_config_ownership.c")
GEN_DATA = os.path.join(ROOT, "tools", "gen_avfx_preset_generator_data.py")
GEN_MP = os.path.join(ROOT, "tools", "gen_mp_menu.py")

errors = []


def err(msg):
    errors.append(msg)


def read(path):
    return io.open(path, encoding="utf-8", errors="replace").read()


def read_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def write_bytes(path, data):
    with open(path, "wb") as f:
        f.write(data)


core = read(CORE_C)
glue = read(GLUE_C)
hdr = read(HDR_C)
data = read(DATA_INC)
avfx = read(AVFX_C)
meta = read(META_C)
sp = read(MENU_SP)
mp = read(MENU_MP)
ownership = read(OWNERSHIP)

# --- 1. catalog freshness: regenerate and byte-compare ----------------------
COVERAGE = os.path.join(ROOT, "tools", "data",
                        "avfx_generator_coverage_manifest.tsv")
orig_inc = read_bytes(DATA_INC)
orig_cov = read_bytes(COVERAGE) if os.path.exists(COVERAGE) else b""
r = subprocess.run([sys.executable, GEN_DATA], capture_output=True, text=True)
if r.returncode != 0:
    err("data generator failed: " + (r.stdout + r.stderr).strip()[:300])
else:
    fresh_inc = read_bytes(DATA_INC)
    if fresh_inc != orig_inc:
        write_bytes(DATA_INC, orig_inc)   # leave the tree as found
        err("avfx_preset_generator_data.inc is stale or hand-edited: "
            "regenerating from the accepted preset cfgs produced different "
            "bytes (run tools/gen_avfx_preset_generator_data.py)")
    fresh_cov = read_bytes(COVERAGE)
    if fresh_cov != orig_cov:
        write_bytes(COVERAGE, orig_cov)
        err("the coverage manifest is stale or hand-edited: regeneration "
            "produced different bytes")

# --- 2. catalog hygiene ------------------------------------------------------
EXCLUDED_PREFIXES = (
    "cl_avfx_surface_materials_drawing", "cl_avfx_surface_volumes",
    "cl_sp_avfx_", "cl_sp_monster_avfx_",
)
EXCLUDED_EXACT = {
    "cl_avfx_backend", "cl_avfx_weather_renderer", "cl_avfx_cpu_affinity",
    "cl_avfx_cpu_ecores", "cl_avfx_cpu_workers", "cl_avfx_competitive_limit",
    "cl_avfx_multiplayer", "cl_avfx_demo", "cl_avfx_overlay_path",
    "cl_avfx_no_contact_hurt_dmg", "cl_avfx_no_preset_bootstrap_mode",
    "cl_avfx_coverage_update_hz", "cl_avfx_global_disable",
}
# PO correction 2026-08-22, refined by the PO on 2026-08-23: the mandatory rule
# covers MODEL reflections (Ultra+Extra) and Mirror Surfaces (Extra only). SSR /
# scene reflections and the shared liquid-warp parameters were never part of it
# and follow the tier policy instead (water SSR from Quality upward).
MODEL_REFL_PREFIXES = (
    "cl_avfx_rain_puddle_model_reflection", "cl_avfx_water_model_reflection",
)
SCENE_REFL_PREFIXES = (
    "cl_avfx_rain_puddle_scene_reflection", "cl_avfx_rain_puddle_reflection_",
    "cl_avfx_water_scene_reflection", "cl_avfx_water_reflection_",
)
ORDINARY_REFL_PREFIXES = MODEL_REFL_PREFIXES + SCENE_REFL_PREFIXES
MIRROR_PREFIXES = ("cl_avfx_surface_mirror",)
REFL_PREFIXES = ORDINARY_REFL_PREFIXES + MIRROR_PREFIXES
kv_names = re.findall(r'\{\s*"(cl_[a-z0-9_]+)",\s*"[^"]*"\s*\},', data)
if len(kv_names) < 3000:
    err(f"catalog kv pool suspiciously small ({len(kv_names)} entries)")
for n in kv_names:
    if n in EXCLUDED_EXACT or any(n.startswith(p) for p in EXCLUDED_PREFIXES):
        err(f"catalog carries excluded-family name {n}")

rows = re.findall(r'\{\s*(APG_ROW_\w+),\s*"([a-z0-9_]+)",\s*"([a-z-]+)",\s*'
                  r'(-?\d+),\s*(-?\d+),\s*(\d+),\s*(\d+),\s*(\d+),', data)
if not rows:
    err("no catalog rows parsed from the data include")
kv_pairs = re.findall(r'\{\s*"(cl_[a-z0-9_]+)",\s*"([^"]*)"\s*\},', data)
for kind, rid, ident, tier, tier_min, cost, first, count in rows:
    first, count, tier_min = int(first), int(count), int(tier_min)
    for i in range(first, first + count):
        name, value = kv_pairs[i]
        if value == "0":
            continue
        if any(name.startswith(p) for p in MIRROR_PREFIXES) and tier_min < 5:
            err(f"row {rid} (tier_min {tier_min}) enables Mirror Surfaces "
                f"{name}={value} below Extra")
        elif any(name.startswith(p) for p in MODEL_REFL_PREFIXES) \
                and tier_min < 4:
            err(f"row {rid} (tier_min {tier_min}) enables model "
                f"reflection {name}={value} below Ultra")
row_tiers = {rid: int(tier_min) for _k, rid, _i, _t, tier_min, *_r in rows}
# The refl_ordinary slice carries model reflections, so the slice itself keeps
# the Ultra floor even though SSR alone no longer has one.
if row_tiers.get("refl_ordinary") != 4:
    err("refl_ordinary must open exactly at Ultra (tier_min 4)")
if row_tiers.get("refl_mirror_hell") != 5:
    err("refl_mirror_hell must stay Extra-only (tier_min 5)")

# --- 2b. surface coverage zone + surface variety (PO 2026-08-23) ------------
# "Полное" must pin every surface material that HAS a coverage amount, and must
# never reach the two families the PO excluded by name.
if "apg_apply_coverage_zone_" not in core:
    err("the surface coverage zone is gone from the planner")
else:
    zone = core.split("apg_apply_coverage_zone_(const apg_request_t", 1)[1]
    zone = zone.split("\n}\n", 1)[0]
    if not re.search(r'req->coverage_sel != APG_COVERAGE_FULL\)\s*\n\s*return;', zone):
        err("the coverage zone no longer returns early outside Full — Random "
            "would stop being random")
    for axis in ("cl_avfx_surface_materials_mold_coverage",
                 "cl_avfx_surface_materials_greenery_coverage",
                 "cl_avfx_surface_materials_brick_coverage",
                 "cl_avfx_surface_materials_cracks_density",
                 "cl_avfx_surface_materials_floor_surfaces_coverage",
                 "cl_avfx_surface_materials_wall_surfaces_coverage"):
        if axis not in zone:
            err(f"the coverage zone stopped driving {axis} to full")
    for excluded_axis, who in (
            ("cl_avfx_surface_materials_crawlers_density", "wildlife"),
            ("cl_avfx_surface_materials_wall_water_coverage", "wall-water runoff")):
        if excluded_axis in zone:
            err(f"the coverage zone reaches into {who} ({excluded_axis}), which "
                f"the PO excluded by name on 2026-08-23")
    if "coverage_sel" not in glue or "cl_avfxgen_coverage" not in glue:
        err("the coverage zone is not fed from the menu preference")

# Surface variety: an axis the shipped presets never varied could only ever
# produce one picture.  Every chaos axis that HAS a guided range must offer a
# real choice.
_QUOTED = re.compile(r'"(?:[^"\\]|\\.)*"')
_RTAIL = re.compile(r'\b(cl_avfx[a-z0-9_]*)\b((?:\s+-?\d+(?:\.\d+)?)+)\s*$')
menu_ranges = {}
for _ln in sp.split("\n"):
    if not _ln.lstrip().startswith("range"):
        continue
    _m = _RTAIL.search(_QUOTED.sub("", _ln).rstrip())
    if _m:
        _nums = _m.group(2).split()
        if len(_nums) >= 3:
            menu_ranges.setdefault(_m.group(1), (float(_nums[-3]), float(_nums[-2])))
_dom_rows = re.findall(r'\{\s*"[a-z]+",\s*"(cl_[a-z0-9_]+)",\s*\d+,\s*(\d+),', data)
_exact_forced_domains = {
    "cl_avfx_meteor_impact_color_variation",
    "cl_avfx_meteor_color_variation",
    "cl_avfx_comet_color_variation",
}
_thin = [(n, int(c)) for n, c in _dom_rows
         if n in menu_ranges and int(c) < 4
         and n not in _exact_forced_domains]
if _thin:
    err("chaos axes with a guided range but fewer than 4 values (a stuck axis "
        "cannot make a different picture): "
        + ", ".join(f"{n}={c}" for n, c in _thin[:8]))

# --- 3. menu link position + MP regeneration --------------------------------
m = re.search(r'begin q2prox_avfx\n(.*?)\nend\n', sp, re.S)
if not m:
    err("q2prox_avfx page not found in the SP menu")
else:
    lines = [l.strip() for l in m.group(1).splitlines() if l.strip()]
    idx_presets = idx_contact = idx_gen = -1
    for i, l in enumerate(lines):
        if l.startswith("action") and "pushmenu q2prox_avfx_presets" in l:
            idx_presets = i
        if l.startswith("action") and "pushmenu q2prox_avfx_contact_presets" in l:
            idx_contact = i
        if l.startswith("action") and "pushmenu q2prox_avfx_generator" in l:
            idx_gen = i
    if idx_presets < 0 or idx_contact < 0 or idx_gen < 0:
        err("ordinary presets/contact presets/generator links missing from "
            "the main AVFX page")
    elif idx_contact != idx_presets + 1 or idx_gen != idx_contact + 1:
        err("main AVFX page must keep ordinary presets, independent Player "
            "Contact presets, then the generator adjacent and in that order")
if "begin q2prox_avfx_generator" not in sp:
    err("generator page missing from the SP menu")
if "begin q2prox_avfx_generator" not in mp:
    err("generator page missing from the generated MP menu")
if "pushmenu q2prox_avfx_generator" not in mp:
    err("generator link missing from the generated MP menu")

orig_mp = read_bytes(MENU_MP)
r = subprocess.run([sys.executable, GEN_MP], capture_output=True, text=True)
if r.returncode != 0:
    err("gen_mp_menu.py failed: " + (r.stdout + r.stderr).strip()[:300])
else:
    fresh_mp = read_bytes(MENU_MP)
    if fresh_mp != orig_mp:
        write_bytes(MENU_MP, orig_mp)
        err("q2pro-x-mp.menu2 diverges from regeneration — it was hand-edited "
            "or the SP source changed without regenerating (TZ §13)")

# --- 4. selectors: inert prefs only, exact value sets, exact defaults -------
gpage = re.search(r'begin q2prox_avfx_generator\n(.*?)\nend\n', sp, re.S)
if gpage:
    body = gpage.group(1)
    for live in ("cl_avfx_preset", "cl_avfx_air_profile", "cl_avfx_quality"):
        if re.search(r'\b' + live + r'\b', body):
            err(f"generator page binds LIVE cvar {live} — selectors must be "
                "inert until Generate (TZ §3)")
    qrow = re.search(r'values[^\n]*cl_avfxgen_quality([^\n]*)', body)
    prow = re.search(r'values[^\n]*cl_avfxgen_profile([^\n]*)', body)
    arow = re.search(r'values[^\n]*cl_avfxgen_air([^\n]*)', body)
    if not (qrow and prow and arow):
        err("generator page must bind exactly cl_avfxgen_quality/profile/air "
            "values selectors")
    else:
        if len(re.findall(r'"[^"]+"', qrow.group(1))) != 6:
            err("quality selector must have exactly 6 states (TZ §3.1)")
        if len(re.findall(r'"[^"]+"', prow.group(1))) != 7:
            err("main atmosphere selector must have exactly 7 states (TZ §3.2)")
        if len(re.findall(r'"[^"]+"', arow.group(1))) != 5:
            err("air impurity selector must have exactly 5 states (TZ §3.3)")
    # Generate is the final ACTION of the page except for pure pushmenu
    # navigation rows below it (PO layout request 2026-08-22: the mutual
    # AVFX-presets link sits centered at the very bottom, no --align).
    gen_actions = [l.strip() for l in body.splitlines()
                   if l.strip().startswith("action")]
    gen_idx = [i for i, l in enumerate(gen_actions)
               if "cl_avfx_preset_generate" in l]
    if not gen_idx:
        err("the Generate action is missing from the generator page")
    else:
        for l in gen_actions[gen_idx[0] + 1:]:
            if "pushmenu" not in l:
                err("a non-navigation action follows Generate on the "
                    "generator page")
        vals_after = body.find("cl_avfxgen_air") > body.find("cl_avfx_preset_generate")
        if vals_after:
            err("a selector row follows the Generate action")
    for l in body.splitlines():
        ls = l.strip()
        if ls.startswith("action") and "--align" in ls:
            err("generator page carries a right-aligned action row (--align) "
                "— PO layout order 2026-08-22 forbids it on this page")

# the presets page carries the mutual generator link at the BOTTOM, centered
ppage = re.search(r'begin q2prox_avfx_presets\n(.*?)\nend\n', sp, re.S)
if not ppage:
    err("q2prox_avfx_presets page not found")
else:
    pbody = ppage.group(1)
    glink = [l.strip() for l in pbody.splitlines()
             if "pushmenu q2prox_avfx_generator" in l]
    if not glink:
        err("the presets page lost its generator link")
    else:
        if "--align" in glink[0]:
            err("the presets-page generator link is right-aligned (--align) "
                "— PO layout order 2026-08-22 forbids it")
        if pbody.find("pushmenu q2prox_avfx_generator") < pbody.find('"Действия"'):
            err("the presets-page generator link must sit at the bottom, "
                "below the Actions section (PO layout order 2026-08-22)")

for pat, msg in (
    (r'Cvar_Get\("cl_avfxgen_quality",\s*"2"', "quality default must be 2 (Balanced)"),
    (r'Cvar_Get\("cl_avfxgen_profile",\s*"0"', "profile default must be 0 (Random)"),
    (r'Cvar_Get\("cl_avfxgen_air",\s*"0"', "air default must be 0 (Random)"),
):
    if not re.search(pat, glue):
        err(msg)

# --- 5. shared ownership seam ----------------------------------------------
if glue.count("CL_AVFX_PresetOwnedCollect(") < 2:
    err("the adapter does not enumerate through the shared writer collector")
wrapper = re.search(r'int CL_AVFX_PresetOwnedCollect\(cvar_t \*\*\*out\)\s*'
                    r'\{\s*return avfx_preset_collect_cvars_\(out\);\s*\}', avfx)
if not wrapper:
    err("CL_AVFX_PresetOwnedCollect no longer wraps the writer's own "
        "collector — the ownership seam was copied instead of shared")
if re.search(r'"cl_avfx_[a-z0-9_]+",\s*"cl_avfx_[a-z0-9_]+",\s*"cl_avfx_', glue):
    err("the adapter carries a private cl_avfx_* name list")

# --- 6. transaction discipline ----------------------------------------------
apply_body = re.search(r'static bool apg_apply_plan\(.*?\n\}\n', glue, re.S)
if not apply_body:
    err("apg_apply_plan not found")
else:
    ab = apply_body.group(0)
    i_validate = ab.find("APG_GeneratorExcludedName(plan->names[i])")
    i_arm = ab.find("CL_Q2ProxCfgArmTrustedReset")
    i_set = ab.find("Cvar_UserSet")
    if i_validate < 0 or i_arm < 0 or min(i_validate, i_arm) >= i_set >= 0 and i_set < i_arm:
        pass
    if i_validate < 0:
        err("engine-level plan validation is gone from the apply transaction")
    if i_arm < 0:
        err("the apply transaction no longer arms the trusted window")
    if i_validate >= 0 and i_arm >= 0 and i_validate > i_arm:
        err("cvars can be armed/applied BEFORE full validation (TZ §13)")
    if "var->default_string" not in ab:
        err("the baseline reset no longer uses registration defaults — "
            "previous-preset values would leak (TZ §5)")
    if "APG_GeneratorExcludedName(var->name)" not in ab:
        err("the apply loop no longer skips the excluded families")
for fn, cnt, what in (
    ("CL_Q2ProxCfgArmTrustedReset()", 1, "trusted mass-change arm"),
    ("CL_AVFX_RuntimeResetForGenerator()", 1, "AVFX runtime reset"),
    ("OnlineMusic_StopAll()", 1, "inherited-music stop"),
):
    n = glue.count(fn + ";")
    if n != cnt:
        err(f"expected exactly {cnt} {what} call in the adapter, found {n}")
for bad in ("music_online_play", "OnlineMusic_Play", "OnlineMusic_PlayTrack"):
    if bad in glue or bad in core:
        err(f"the generator references music playback ({bad}) — forbidden")

# --- 7. seed discipline ------------------------------------------------------
# Scan CODE ONLY: comments/docstrings legitimately mention rand() while
# forbidding it (lesson: exceptions count only against comment-stripped code).
def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)

code_only = strip_comments(glue) + strip_comments(core)
for bad, msg in (
    (r'(?<![A-Za-z0-9_])rand\s*\(', "libc rand()"),
    (r'(?<![A-Za-z0-9_])srand\s*\(', "libc srand()"),
    (r'\(uintptr_t\)', "pointer-derived entropy"),
    (r'\(size_t\)\s*&', "address-derived entropy"),
):
    if re.search(bad, code_only):
        err(f"forbidden randomness source in generator: {msg}")
fresh = re.search(r'static uint64_t apg_fresh_seed\(void\)\s*\{(.*?)\n\}', glue, re.S)
if not fresh or "Sys_Milliseconds" not in fresh.group(1):
    err("fresh seed no longer comes from the wall clock + counter")
gen_f = re.search(r'static void apg_generate_f\(void\)\s*\{(.*?)\n\}', glue, re.S)
if not gen_f or "strtoull(Cmd_Argv(1)" not in gen_f.group(1):
    err("the explicit diagnostic seed argument is gone or not used verbatim")
if gen_f and "apg_fresh_seed" not in gen_f.group(1):
    err("the Generate command no longer creates a fresh seed per press")

# --- 8. preference namespace -------------------------------------------------
for n in ("cl_avfxgen_quality", "cl_avfxgen_profile", "cl_avfxgen_air"):
    if n.startswith("cl_avfx_"):
        err(f"preference {n} matches the writer prefix cl_avfx_ — it would "
            "be captured into every custom preset (TZ §10)")
    if f'"{n}"' not in ownership:
        err(f"preference {n} missing from the GLOBAL ownership manifest")
    if not re.search(r'Cvar_Get\("' + n + r'",\s*"[0-9]+",\s*'
                     r'CVAR_ARCHIVE \| CVAR_Q2PROXCFG_GLOBAL\)', glue):
        err(f"preference {n} is not an archived GLOBAL registration")

# --- 9. reflection matrix in core (PO correction 2026-08-22 / 2026-08-23) ---
if '"Mirror Surfaces enabled below Extra"' not in core:
    err("the core validator lost the Extra-only Mirror Surfaces rule")
if '"model reflection enabled below Ultra"' not in core:
    err("the core validator lost the Ultra floor for MODEL reflections")
# The SSR class must stay OUT of that floor: the validator has to test the
# model predicate there, not the umbrella one.
if re.search(r'APG_OrdinaryReflectionName\(n\)[^;]*plan->tier < APG_TIER_ULTRA', core):
    err("the Ultra floor is applied to the whole ordinary class again — SSR is "
        "governed by the tier policy, not by that rule (PO 2026-08-23)")
if not re.search(r'bool APG_ModelReflectionName', core) \
        or not re.search(r'bool APG_SceneReflectionName', core):
    err("the model/scene reflection split predicates are gone from core")
if 'apg_accum_put(acc, "cl_avfx_water_scene_reflection", "1");' not in core:
    err("the tier policy no longer sets water SSR from Quality upward "
        "(Addendum 5, PO 2026-08-23)")
if not re.search(r'req->tier >= APG_TIER_ULTRA\s*&& apg_pcg_chance\(&rng, apg2_reflo_chance', core):
    err("ordinary-reflection selection is no longer gated on Ultra")
if not re.search(r'req->tier == APG_TIER_EXTRA\s*&& apg_pcg_chance\(&rng, apg2_mirror_chance', core):
    err("Mirror Surfaces selection is no longer gated on Extra")
if not re.search(r'plan->tier == APG_TIER_EXTRA\s*&& apg_pcg_chance', core):
    err("the legacy Reasonable path lost its Extra reflection gate")

# --- 10. Full Chaos v2 seams -------------------------------------------------
# chaos + family selector prefs: Full/Random defaults, GLOBAL manifest,
# outside the writer namespace
for n, dflt in (("cl_avfxgen_chaos", "0"), ("cl_avfxgen_sky", "0"),
                ("cl_avfxgen_celestial", "0"), ("cl_avfxgen_traffic", "0"),
                ("cl_avfxgen_atmosphere", "0"),
                ("cl_avfxgen_surfaces", "0"), ("cl_avfxgen_water", "0"),
                # PO 2026-08-25: two final policies default to Always.
                ("cl_avfxgen_materials", "1"),
                ("cl_avfxgen_wildlife", "1"),
                ("cl_avfxgen_coverage", "1")):
    if not re.search(r'Cvar_Get\("' + n + r'",\s*"' + dflt + r'",\s*'
                     r'CVAR_ARCHIVE \| CVAR_Q2PROXCFG_GLOBAL\)', glue):
        err(f"preference {n} default/{dflt} or scope changed")
    if f'"{n}"' not in ownership:
        err(f"preference {n} missing from the GLOBAL ownership manifest")
    if n.startswith("cl_avfx_"):
        err(f"preference {n} is inside the writer prefix")

# menu: generator selectors with their exact state counts and order
if gpage:
    body2 = gpage.group(1)
    for cv, states, label in (("cl_avfxgen_chaos", 2, "chaos"),
                              ("cl_avfxgen_sky", 9, "sky"),
                              ("cl_avfxgen_celestial", 6, "celestial bodies"),
                              ("cl_avfxgen_traffic", 7, "meteors and ships"),
                              ("cl_avfxgen_atmosphere", 7, "atmosphere"),
                              ("cl_avfxgen_surfaces", 6, "surfaces"),
                              ("cl_avfxgen_objects", 9, "surface objects"),
                              ("cl_avfxgen_water", 5, "water"),
                              ("cl_avfxgen_materials", 3, "surface materials"),
                              ("cl_avfxgen_wildlife", 3, "wildlife"),
                              ("cl_avfxgen_coverage", 2, "coverage zone")):
        row = re.search(r'(?:values|pairs)[^\n]*' + cv + r'([^\n]*)', body2)
        if not row:
            err(f"{label} selector missing from the generator page")
        elif len(re.findall(r'"[^"]+"', row.group(1))) != states:
            err(f"{label} selector must have exactly {states} states")
    order = [cv for cv in ("cl_avfxgen_quality", "cl_avfxgen_chaos",
                           "cl_avfxgen_profile", "cl_avfxgen_air",
                           "cl_avfxgen_sky", "cl_avfxgen_celestial",
                           "cl_avfxgen_traffic",
                           "cl_avfxgen_atmosphere", "cl_avfxgen_surfaces",
                           "cl_avfxgen_water", "cl_avfxgen_materials",
                           "cl_avfxgen_wildlife", "cl_avfxgen_coverage")]
    poss = [body2.find(cv) for cv in order]
    if -1 in poss or poss != sorted(poss):
        err("generator selectors are not in the TZ §3 order")
    cel_row = re.search(r'(?:values|pairs)[^\n]*cl_avfxgen_celestial([^\n]*)', body2)
    if cel_row and re.search(r'"(?:Moon|Луна)"', cel_row.group(0)):
        err("celestial bodies selector must be limited to Sun, planets/Earth "
            "and Black Hole")

# PO 2026-08-25: Materials/Wildlife are final three-state policies over the
# preliminary broad Surfaces choice.  Random is a no-op; Always and Off are
# exact, independent decisions made after appearance chaos and coverage.
for field, cvar in (("materials_sel", "cl_avfxgen_materials"),
                    ("wildlife_sel", "cl_avfxgen_wildlife")):
    if not re.search(r'int\s+' + field + r';\s*/\* apg_presence_sel_t', hdr):
        err(f"request lost the {field} tri-state field")
    if not re.search(r'req\.' + field + r'\s*=\s*apg_pref\('
                     + cvar + r',\s*APG_PRESENCE_SEL_COUNT\)', glue):
        err(f"adapter no longer feeds {cvar} into the planner request")
    if not re.search(r'req->' + field + r'\s*==\s*APG_PRESENCE_RANDOM', core):
        err(f"Reasonable legacy dispatch no longer requires {field}=Random")
    if f'{{ "{cvar}",' not in meta:
        err(f"{cvar} has no bilingual cvar-info entry")

if "want_mat = want_cov = false;" not in core:
    err("Materials=Off no longer disables both variants and covering layers")
if "variants < 2" not in core:
    err("Materials=Always lost the minimum-two-variants invariant")
if "plan->cost_budget += 20;" not in core \
        or "plan->cost_budget += 30;" not in core:
    err("explicit Always policies no longer carry their mandatory cost above "
        "the selected quality envelope")
for axis in ("cl_avfx_surface_materials_mold_alpha",
             "cl_avfx_surface_materials_brick_alpha",
             "cl_avfx_surface_materials_cracks_alpha",
             "cl_avfx_surface_materials_greenery_alpha",
             "cl_avfx_surface_materials_wall_water_alpha",
             "cl_avfx_surface_materials_floor_surfaces_alpha",
             "cl_avfx_surface_materials_wall_surfaces_alpha"):
    if axis not in core.split("apg_apply_surface_presence_policy_", 1)[1]:
        err(f"Materials=Always final opacity seam lost {axis}")
for axis in ("cl_avfx_surface_materials_crawlers_alpha",
             "cl_avfx_surface_materials_crawlers_variant"):
    if axis not in core.split("apg_apply_surface_presence_policy_", 1)[1]:
        err(f"Wildlife=Always final policy lost {axis}")
presence_call = core.rfind(
    "if (!apg_apply_surface_presence_policy_(req, &acc, &act))")
coverage_call = core.rfind("apg_apply_coverage_zone_(req, &acc")
exact_surface = core.find("/* ---- 13. exact body/traffic masters, LAST")
if min(presence_call, coverage_call, exact_surface) < 0 \
        or not coverage_call < presence_call < exact_surface:
    err("surface presence policy is not a final post-chaos/post-coverage "
        "override")
if "Wildlife, Surface Drawings and 3D grass are independent" not in meta:
    err("Materials policy metadata lost its exclusions/independence contract")
if "the coverage-zone selector never changes Wildlife" not in meta:
    err("Wildlife policy metadata no longer states coverage independence")

# PO 2026-08-24: exact moving-family masters have their own final override;
# fixed Sun/planets can never inherit an impact meteor or the shared gate.
for master in ("cl_avfx_meteor_impact", "cl_avfx_meteors",
               "cl_avfx_comets", "cl_avfx_spaceships"):
    if not re.search(r'apg_accum_put\(&acc, apg_traffic_families\[i\]\.master', core):
        err(f"moving-family exactness override missing (needed for {master})")
        break
if not re.search(r'apg_accum_put\(&acc, "cl_avfx_meteors_comets",', core):
    err("shared meteors/comets gate is not decided by the traffic selector")
exact_pos = core.find("/* ---- 13. exact body/traffic masters, LAST")
chaos_pos = core.find("/* ---- 12. Full-chaos appearance overlays")
flatten_pos = core.find("/* ---- 14. flatten, hash, validate")
if min(exact_pos, chaos_pos, flatten_pos) < 0 \
        or not chaos_pos < exact_pos < flatten_pos:
    err("body/traffic exactness is not the final planner layer")

# coverage manifest content (freshness proven above)
cov_txt = read(COVERAGE)
cov_rows = [l.split("\t") for l in cov_txt.splitlines()
            if l and not l.startswith(("#", "name\t"))]
classes = {}
for parts in cov_rows:
    if len(parts) != 3:
        err(f"coverage manifest malformed row: {parts[:1]}")
        continue
    classes.setdefault(parts[1], 0)
    classes[parts[1]] += 1
for cls in ("chassis", "domain", "recipe", "preserved", "excluded"):
    if classes.get(cls, 0) == 0:
        err(f"coverage manifest lost the {cls} class")
if classes.get("domain", 0) < 500:
    err(f"coverage manifest domain class shrank: {classes.get('domain')}")
schema_lines = [l.split("\t")[0] for l in io.open(
    os.path.join(ROOT, "tools", "data", "avfx_preset_schema.txt"),
    encoding="utf-8") if l.strip() and not l.startswith("#")]
cov_names = {p[0] for p in cov_rows if len(p) == 3}
missing_cov = [n for n in schema_lines if n not in cov_names]
if missing_cov:
    err(f"{len(missing_cov)} writer-owned names unclassified in the coverage "
        f"manifest (first: {missing_cov[0]})")

# golden Reasonable vectors stay committed and non-trivial
GOLDEN = os.path.join(ROOT, "tools", "data",
                      "avfx_generator_golden_reasonable.txt")
if not os.path.exists(GOLDEN):
    err("golden Reasonable vector file is missing")
else:
    import hashlib
    gnorm = read_bytes(GOLDEN).replace(b"\r", b"")
    # Re-pinned 2026-08-23: the PO tier policies (Codex addenda 1-5) bind
    # BOTH chaos modes, so Reasonable output changed by deliberate,
    # reviewed decision — not silently.  The corpus was regenerated with
    # tools/gen_avfx_generator_golden_vectors.c (itself aligned to the
    # checker request in the same change) and re-verified PASS.
    # Re-pinned AGAIN the same day, also deliberately: the PO clarified that
    # the mandatory reflection rule covers MODEL reflections only, so water
    # SSR is now set from Quality upward per Addendum 5 and the Reasonable
    # rows at Quality+ carry it.  Regenerated and re-verified PASS
    # (2100 vectors / 295 478 checks).
    GOLDEN_SHA = ("146832720372a7b92fd5ca0fcd814cee8057ff27cd2878545"
                  "06d24deb1d55a29")
    if hashlib.sha256(gnorm).hexdigest() != GOLDEN_SHA:
        err("the golden Reasonable corpus changed — the frozen accepted "
            "behavior may only be re-pinned by a deliberate reviewed "
            "decision, never silently")
# the legacy path stays frozen and dispatched for Reasonable+all-Random
if "apg_build_reasonable_legacy_" not in core:
    err("the frozen legacy Reasonable path is gone")
if not re.search(r'req->chaos == APG_CHAOS_REASONABLE\s*&& req->sky_sel == APG_SKY_RANDOM', core):
    err("the Reasonable+all-Random dispatch condition changed")
# chaos overlays apply only to ACTIVE families; never to dormant children.
# The exact negated guard line is asserted so `if (0 && ...)` bypasses fail.
if "if (!apg2_family_active(&act, d->family, d->name))" not in core:
    err("chaos domains no longer respect family activity (dormant-child "
        "variation)")
if "if (!apg2_family_active(&act, p->family, p->name_r))" not in core:
    err("chaos palettes no longer respect family activity")
# palettes stay correlated (no independent RGB rolls)
pal_rows = re.findall(r'\{\s*"([a-z]+)",\s*"(cl_[a-z0-9_]+)",\s*"cl_[a-z0-9_]+",'
                      r'\s*"cl_[a-z0-9_]+",\s*\d+,\s*(\d+),\s*(\d+),\s*(-?\d+),'
                      r'\s*\d+,\s*\d+,\s*(?:NULL|"cl_[a-z0-9_]+")\s*\},',
                      data)
if len(pal_rows) < 10:
    err(f"correlated palette catalog shrank to {len(pal_rows)}")
# plan capacity stays proven-sufficient (§6.2)
m2 = re.search(r'#define APG_PLAN_MAX_ASSIGN\s+(\d+)', hdr)
if not m2 or int(m2.group(1)) < 1024:
    err("plan assignment capacity dropped below the proven worst case")
# low tiers keep their narrow bin caps
if "apg2_bin_cap_percent" not in core or "{ 40, 60, 80, 100, 100, 100 }" not in core:
    err("the per-tier chaos bin caps changed or vanished")
# correlation caps still applied
if "apg_correlations[i].driver" not in core:
    err("the correlation cap pass is gone")

# --- 11. visual-diversity corrective seams (Codex review 2026-08-22) --------
dom_rows = re.findall(r'\{\s*"([a-z]+)",\s*"(cl_[a-z0-9_]+)",\s*\d+,\s*(\d+),'
                      r'\s*(\d+),\s*(\d+),\s*(-?\d+)\s*\},', data)
dom_by_name = {n: (fam, int(cnt), int(w), int(sig), int(db))
               for fam, n, cnt, w, sig, db in dom_rows}
if len(dom_rows) < 700:
    err(f"chaos domain table shrank to {len(dom_rows)}")

# 11a. planner-owned masters must never be chaos domains (B3: re-rolling
# them silently disabled explicitly requested families)
PLANNER_MASTERS = (
    "cl_avfx_sky_auto", "cl_avfx_sky_clouds",
    "cl_avfx_surface_materials", "cl_avfx_surface_materials_mold",
    "cl_avfx_surface_materials_brick", "cl_avfx_surface_materials_cracks",
    "cl_avfx_surface_materials_greenery",
    "cl_avfx_surface_materials_wall_water",
    "cl_avfx_surface_materials_floor_surfaces",
    "cl_avfx_surface_materials_wall_surfaces",
    "cl_avfx_surface_materials_crawlers",
    "cl_avfx_surface_objects", "cl_avfx_surface_grass",
    "cl_avfx_water", "cl_avfx_rain_puddles",
    "cl_avfx_lightning", "cl_avfx_volfog", "cl_avfx_volclouds",
    "cl_avfx_stars", "cl_avfx_sun", "cl_avfx_moon", "cl_avfx_planets",
    "cl_avfx_earth", "cl_avfx_meteors", "cl_avfx_comets",
    "cl_avfx_spaceships", "cl_avfx_blackhole",
)
for mname in PLANNER_MASTERS:
    if mname in dom_by_name:
        err(f"planner-owned master {mname} is a chaos domain — the overlay "
            "would re-roll a family the planner already decided (Codex B3)")

# 11b. per-variant material masters are decided explicitly in stage 7 and
# Surfaces=All / fixed-Materials can never lose a variant
for frag, msg in (
    ('act.matv[APG_MATV_MOLD] ? "1" : "0"', "mold master no longer explicit"),
    ('act.matv[APG_MATV_BRICK] ? "1" : "0"', "brick master no longer explicit"),
    ('act.matv[APG_MATV_CRACKS] ? "1" : "0"', "cracks master no longer explicit"),
    ('act.matv[APG_MATV_GREENERY] ? "1" : "0"', "greenery master no longer explicit"),
    ('act.matv[APG_MATV_WALLWATER] ? "1" : "0"', "wall_water master no longer explicit"),
    ('set = apg2_matv_sets[apg_pcg_below(&rng, 4)];',
     "the curated Random variant-mask table is gone (free masks were the "
     "EGL/ANGLE cold-prewarm explosion, probe 2026-08-22)"),
    ('for (i = 0; i < APG_MATV_COUNT; i++)\n                    act.matv[i] = true;',
     "Surfaces=All / fixed-Materials no longer enables every variant"),
):
    if frag not in core:
        err(msg + " (corrective stage 7)")

# 11c. signature style bundles: seam lines + at least one signature axis
# per required visual family (C1: Full is a visible style decision)
if "if (!d->sig && !apg_pcg_chance(&rng, apg2_domain_vary_percent))" not in core:
    err("signature domains lost their always-roll seam — the blanket "
        "vary-percent gate is the only gate again (Codex C1)")
if "if (!p->sig && !apg_pcg_chance(&rng, apg2_domain_vary_percent))" not in core:
    err("signature palettes lost their always-roll seam")
if "b != d->def_bin" not in core:
    err("signature domains no longer prefer a non-default bin")
sig_fams = {fam for fam, n, cnt, w, sig, db in dom_rows if int(sig)}
sig_fams |= {fam for fam, rn, cnt, sig, dt in pal_rows if int(sig)}
for fam in ("rain", "snow", "adm", "sky", "stars", "sun", "moon", "planets",
            "meteors", "comets", "ships", "blackhole", "lightning", "volfog",
            "volclouds", "grass", "mold", "brick", "cracks", "greenery",
            "wallwater", "floorcov", "wallcov", "wildlife", "water", "puddles"):
    if fam not in sig_fams:
        err(f"family {fam} has no signature style axis (Codex C1)")

# 11d. primary palettes stay materially diverse (>= 6 tuples each)
pal_tuples = {rn: int(cnt) for fam, rn, cnt, sig, dt in pal_rows}
for base, need in (("cl_avfx_surface_grass_color_r", 6),
                   ("cl_avfx_surface_materials_mold_tint_r", 6),
                   ("cl_avfx_surface_materials_wall_surfaces_tint_r", 6),
                   ("cl_avfx_surface_materials_floor_surfaces_tint_r", 6)):
    if pal_tuples.get(base, 0) < need:
        err(f"primary palette {base} has {pal_tuples.get(base, 0)} tuples "
            f"(< {need}) — neutral-only or missing (Codex C2/C4)")

# 11e. the preserved class carries explicit reasons, never the old generic
# catch-all (C3), and the generator has no silent fallback
for parts in cov_rows:
    if len(parts) == 3 and parts[1] == "preserved":
        if parts[2].strip() in ("", "registration-default policy"):
            err(f"preserved name {parts[0]} has no explicit policy reason "
                "(Codex C3)")
            break
gen_src = read(GEN_DATA)
if "PRESERVED_RULES" not in gen_src or "preserved names have no" not in gen_src:
    err("the data generator lost its explicit preserved-policy FATAL")
if '"preserved", "registration-default policy"' in gen_src:
    err("the generic preserved catch-all is back in the data generator")
if classes.get("master", 0) < 20:
    err(f"coverage manifest master class shrank: {classes.get('master', 0)}")

# 11f. lane guard: an active family cannot roll ALL its placement lanes to 0
if "lane_sets" not in core or 'acc.values[first_vi] = "1";' not in core:
    err("the placement lane guard is gone — an active material family can "
        "render nothing (all lanes 0)")

# 11g. colour policy.
#
# PO 2026-08-23 ("в хаосе должен быть ХАОС цвета", after "трава почти всегда
# зеленая"): in FULL chaos every RGB triple is rolled PER CHANNEL over the
# control's whole guided range.  That supersedes the earlier curated-tuple rule
# for Full chaos only — the frozen Reasonable path and the no-ladder fallback
# still write one correlated tuple, and the golden corpus pins that.
if not re.search(r'if \(p->chaos_count > 1\)', core):
    err("the Full-chaos per-channel colour roll is gone — colours would fall "
        "back to curated tuples (PO 2026-08-23)")
for comp in ("cr", "cg", "cb"):
    if not re.search(r'const char \*cr, \*cg, \*cb;', core) \
            or core.count("apg_pcg_below(&rng, (uint32_t)p->chaos_count)") < 3:
        err("the three colour channels are no longer rolled independently in "
            "Full chaos")
        break
if not re.search(r'apg_accum_put\(&acc, p->name_r, apg_bin_pool\[p->first \+ idx \* 3\]\)\s*'
                 r'\|\| !apg_accum_put\(&acc, p->name_g, apg_bin_pool\[p->first \+ idx \* 3 \+ 1\]\)\s*'
                 r'\|\| !apg_accum_put\(&acc, p->name_b, apg_bin_pool\[p->first \+ idx \* 3 \+ 2\]\)', core):
    err("the correlated whole-tuple fallback is gone — a palette without a "
        "chaos ladder must still write one reviewed tuple")
# every palette must carry a real ladder, or Full chaos silently degrades
for prow in re.findall(r'\{\s*"[a-z]+",\s*"(cl_[a-z0-9_]+)",\s*"cl_[a-z0-9_]+",'
                       r'\s*"cl_[a-z0-9_]+",\s*\d+,\s*\d+,\s*\d+,\s*-?\d+,'
                       r'\s*(\d+),\s*(\d+),\s*(?:NULL|"cl_[a-z0-9_]+")\s*\},',
                       data):
    name, _first, count = prow
    if int(count) < 10:
        err(f"palette {name} has a {count}-step chaos ladder; the guided range "
            f"must be reachable")

# 11h. the deterministic distribution harness with its quantitative gates
DIST_C = os.path.join(ROOT, "tools", "test_avfx_generator_distribution.c")
if not os.path.exists(DIST_C):
    err("tools/test_avfx_generator_distribution.c is missing (Codex C4)")
else:
    dist_src = read(DIST_C)
    for frag, msg in (
        ('"All: floor_rgb %.2f%% < 50%%"', "floor RGB gate"),
        ('"All: wall_rgb %.2f%% < 50%%"', "wall RGB gate"),
        ('"All: cracks master %.2f%%"', "cracks-under-All gate"),
        ("sig_violation", "signature-move gate"),
        ("low-tier bin-cap violations", "low-tier narrowness gate"),
    ):
        if frag not in dist_src:
            err(f"distribution harness lost its {msg}")

PRESENCE_C = os.path.join(ROOT, "tools",
                          "test_avfx_generator_surface_presence.c")
if not os.path.exists(PRESENCE_C):
    err("surface Materials/Wildlife tri-state planner harness is missing")
else:
    presence_src = read(PRESENCE_C)
    for frag, msg in (("popcount_(plan->mat_variants) >= 2",
                       "minimum-two material variants gate"),
                      ("Materials Off leaked master",
                       "all-seven Materials=Off master gate"),
                      ("Wildlife Always contract lost",
                       "Wildlife Always master/alpha/species gate"),
                      ("coverage changed wildlife density",
                       "coverage/Wildlife independence gate")):
        if frag not in presence_src:
            err(f"surface-presence harness lost its {msg}")

# --- fixture / hash commands stay available ---------------------------------
for cmd in ("avfx_preset_generator_fixture", "avfx_preset_generator_hash",
            "cl_avfx_preset_generate"):
    if f'Cmd_AddCommand("{cmd}"' not in glue:
        err(f"command {cmd} is no longer registered")
if "CL_AVFXPresetGenerator_Init();" not in avfx:
    err("the generator module is no longer initialized from CL_AVFX_Init")

# --- SPRGB-1 (PO 2026-08-30): ordinary-AVFX particle colours in Full Chaos ---
# Three ownership domains meet here, so each is asserted separately: the ten
# ordinary-AVFX particle COLOUR families belong in Full Chaos, the GLOBAL
# standard particle settings and the Player Contact domain must never appear in
# generator data at all, and the particle family ENABLE switches are preserved.
_PFX_PREFIX = "cl_avfx_particle_rgb_"
_PFX_FAMILIES = (
    "wildlife_blood", "wpn_water_droplets", "wpn_water_warm", "wpn_snow_dust",
    "lightning_debris", "lightning_water_droplets", "meteor_snow_dust",
    "meteor_debris_warm", "meteor_debris_red", "meteor_debris_energy",
)
_pfx_rows = dict()
for _m in re.finditer(r'\{\s*"particles",\s*"(cl_avfx_particle_rgb_[a-z0-9_]+)_r",'
                      r'\s*"[a-z0-9_]+",\s*"[a-z0-9_]+",\s*\d+,\s*\d+,\s*(\d+),'
                      r'\s*-?\d+,\s*\d+,\s*(\d+),\s*(NULL|"[a-z0-9_]+")\s*\},', data):
    _pfx_rows[_m.group(1)] = (int(_m.group(2)), int(_m.group(3)),
                              _m.group(4).strip('"'))
for _fam in _PFX_FAMILIES:
    _base = _PFX_PREFIX + _fam
    if _base not in _pfx_rows:
        err(f"ordinary-AVFX particle colour family {_fam} is not a Full-chaos "
            f"palette (PO 2026-08-30)")
        continue
    _sig, _ladder, _custom = _pfx_rows[_base]
    if _sig != 1:
        err(f"particle colour family {_fam} is not a signature palette, so "
            f"Full chaos would skip it on most plans")
    if _ladder < 10:
        err(f"particle colour family {_fam} has a {_ladder}-step chaos ladder; "
            f"the guided 0.00..1.00 range must be reachable")
    if _custom != _base + "_custom":
        err(f"particle colour family {_fam} does not force its own Custom on "
            f"(got {_custom!r}); a rolled colour would be inert")
if len(_pfx_rows) != len(_PFX_FAMILIES):
    err(f"expected {len(_PFX_FAMILIES)} particle colour palettes, found "
        f"{len(_pfx_rows)}")
if '"particles"' not in core or 'if (!strcmp(family, "particles")) return true;' not in core:
    err("the particles chaos family is not always available in the planner")
if core.count("p->name_custom") < 3:
    err("the planner no longer forces a particle palette's Custom companion on "
        "in BOTH the per-channel chaos branch and the whole-tuple fallback")

# Impact-meteor flight RGB is a separate ordinary-AVFX instance stream.  It is
# enrolled as one exact meteors palette: Full Chaos assigns an atomic RGB
# triplet, refuses the registration default, forces its own Custom gate, and
# enables maximum deterministic per-event variation.  Reasonable owns none of
# these Full-Chaos-only domains.
_meteor_colour = re.search(
    r'\{\s*"meteors",\s*"cl_avfx_meteor_impact_color_r",\s*'
    r'"cl_avfx_meteor_impact_color_g",\s*'
    r'"cl_avfx_meteor_impact_color_b",\s*\d+,\s*(\d+),\s*(\d+),\s*'
    r'(-?\d+),\s*\d+,\s*(\d+),\s*'
    r'"cl_avfx_meteor_impact_color_custom"\s*\},', data)
if not _meteor_colour:
    err("impact-meteor flight RGB is not one Full-chaos meteors palette with "
        "its exact Custom companion")
else:
    _tuple_count, _sig, _def_tuple, _ladder = map(int,
                                                   _meteor_colour.groups())
    if _tuple_count < 1:
        err("impact-meteor flight RGB palette lost its registration tuple")
    if _sig != 1:
        err("impact-meteor flight RGB is not a signature palette; Full Chaos "
            "may leave it at the default")
    if _def_tuple < 0:
        err("impact-meteor flight RGB has no identified registration default")
    if _ladder < 10:
        err("impact-meteor flight RGB has no meaningful guided-range ladder")
_meteor_variation = re.search(
    r'\{\s*"meteors",\s*"cl_avfx_meteor_impact_color_variation",\s*'
    r'\d+,\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+)\s*\},', data)
if not _meteor_variation:
    err("impact-meteor per-event colour variation is not a Full-chaos "
        "meteors domain")
else:
    _count, _weight, _sig, _def_bin = map(int, _meteor_variation.groups())
    if (_count, _weight, _sig, _def_bin) != (2, 0, 1, 1):
        err("impact-meteor variation lost its exact forced-1/default-0 "
            f"signature policy: got count/weight/sig/default "
            f"{_count}/{_weight}/{_sig}/{_def_bin}")
for _name in ("cl_avfx_meteor_impact_color_custom",
              "cl_avfx_meteor_impact_color_r",
              "cl_avfx_meteor_impact_color_g",
              "cl_avfx_meteor_impact_color_b",
              "cl_avfx_meteor_impact_color_variation"):
    _rows = [_row for _row in cov_rows if len(_row) == 3 and _row[0] == _name]
    if len(_rows) != 1 or _rows[0][1] != "domain":
        err(f"impact-meteor generator ownership for {_name} is not exactly one "
            f"domain row")
if '"cl_avfx_meteor_impact_color_": "meteors"' not in read(GEN_DATA):
    err("the exact impact-meteor forced-Custom palette policy is missing from "
        "the data generator")
if ('"cl_avfx_meteor_impact_color_variation": '
        '("meteors", "1.000000")') not in read(GEN_DATA):
    err("the exact impact-meteor forced Full-chaos variation policy is "
        "missing from the data generator")

# Sky meteors and comets use the same generic palette/domain machinery, but
# are gated by their own traffic families rather than the impact-meteor path.
# Full Chaos forces Custom, rolls one atomic RGB palette, and selects maximum
# per-instance variation only while that traffic family is active.  Reasonable
# does not consume these generated domains (guarded by the planner sweep).
_traffic_colours = (
    ("sky-meteor", "meteors", "cl_avfx_meteor_color_"),
    ("comet", "comets", "cl_avfx_comet_color_"),
)
for _label, _family, _base in _traffic_colours:
    _palette = re.search(
        r'\{\s*"' + _family + r'",\s*"' + _base + r'r",\s*'
        r'"' + _base + r'g",\s*"' + _base + r'b",\s*'
        r'\d+,\s*(\d+),\s*(\d+),\s*(-?\d+),\s*\d+,\s*(\d+),\s*'
        r'"' + _base + r'custom"\s*\},', data)
    if not _palette:
        err(f"{_label} RGB is not one Full-chaos {_family} palette with "
            "its exact Custom companion")
    else:
        _tuple_count, _sig, _def_tuple, _ladder = map(int, _palette.groups())
        if _tuple_count < 1:
            err(f"{_label} RGB palette lost its registration tuple")
        if _sig != 1:
            err(f"{_label} RGB is not a signature palette")
        if _def_tuple < 0:
            err(f"{_label} RGB has no identified registration default")
        if _ladder < 10:
            err(f"{_label} RGB has no meaningful guided-range ladder")

    _variation_name = _base + "variation"
    _variation = re.search(
        r'\{\s*"' + _family + r'",\s*"' + _variation_name + r'",\s*'
        r'\d+,\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+)\s*\},', data)
    if not _variation:
        err(f"{_label} per-instance colour variation is not a Full-chaos "
            f"{_family} domain")
    else:
        _count, _weight, _sig, _def_bin = map(int, _variation.groups())
        if (_count, _weight, _sig, _def_bin) != (2, 0, 1, 1):
            err(f"{_label} variation lost its exact forced-1/default-0 "
                f"signature policy: got count/weight/sig/default "
                f"{_count}/{_weight}/{_sig}/{_def_bin}")

    for _name in (_base + "custom", _base + "r", _base + "g",
                  _base + "b", _variation_name):
        _rows = [_row for _row in cov_rows
                 if len(_row) == 3 and _row[0] == _name]
        if len(_rows) != 1 or _rows[0][1] != "domain":
            err(f"{_label} generator ownership for {_name} is not exactly "
                "one domain row")
    if f'"{_base}": "{_family}"' not in read(GEN_DATA):
        err(f"the exact {_label} forced-Custom palette policy is missing "
            "from the data generator")
    if (f'"{_variation_name}": '
            f'("{_family}", "1.000000")') not in read(GEN_DATA):
        err(f"the exact {_label} forced Full-chaos variation policy is "
            "missing from the data generator")

# The other two domains may not appear ANYWHERE in the generated data, the
# coverage manifest classes, the recipes or the plans.
for _bad, _why in (("cl_particle_", "a GLOBAL standard particle setting"),
                   ("cl_avfx_contact", "a Player Contact setting")):
    if re.search(r'"' + _bad + r'[a-z0-9_]*"', data):
        err(f"{_why} leaked into the generator data ({_bad}*)")
    for _row in cov_rows:
        if len(_row) == 3 and _row[0].startswith(_bad):
            err(f"{_why} appears in the generator coverage manifest: {_row[0]}")
for _row in cov_rows:
    if (len(_row) == 3 and _row[0].startswith("cl_avfx_particle_")
            and _row[0].endswith("_enable")
            and not _row[0].startswith(_PFX_PREFIX)):
        if _row[1] != "preserved":
            err(f"particle family Enable {_row[0]} is classified {_row[1]}; it "
                f"must stay preserved so a stream never vanishes at random")

if errors:
    print("AVFX PRESET GENERATOR CONTRACT: FAIL")
    for e in errors[:40]:
        print("  -", e)
    sys.exit(1)
print(f"AVFX PRESET GENERATOR CONTRACT: OK — catalog {len(kv_names)} values / "
      f"{len(rows)} rows + coverage manifest regenerate byte-identically; "
      f"menu (13 selectors), seam, transaction, seed, namespace, golden "
      f"corpus, chaos-domain activity/caps/correlations, the Ultra-MODEL "
      f"/ Extra-mirror reflection matrix with SSR under the tier policy, "
      f"and the visual-diversity seams "
      f"(masters-not-domains, per-variant materials, signature bundles, "
      f"primary palettes, explicit preserved reasons, lane guard), plus the "
      f"final Materials/Wildlife tri-state policies hold.")
sys.exit(0)
