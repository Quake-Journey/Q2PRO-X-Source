#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate src/client/avfx_preset_generator_data.inc — the curated data
catalog of the AVFX Preset Generator (TZ 2026-08-21 §7).

Every value the generator can ever assign is taken VERBATIM from an accepted
shipped preset cfg under baseq2/q2pro-x/visual_presets (reviewed values), or
is the runtime registration default (reviewed by shipping), or is a metal
recipe ID from the accepted covering manifest. This script never
invents numbers.  It compresses each source into a delta against the captured
runtime schema defaults and slices theme sources into curated family scopes.

Regenerate after any accepted preset retune:

    python tools/gen_avfx_preset_generator_data.py

The static contract guard regenerates and byte-compares the committed .inc,
so a stale catalog is a RED, not a silent drift.
"""
import hashlib
import io
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VP = os.path.join(ROOT, "baseq2", "q2pro-x", "visual_presets")
SCHEMA = os.path.join(ROOT, "tools", "data", "avfx_preset_schema.txt")
OUT = os.path.join(ROOT, "src", "client", "avfx_preset_generator_data.inc")
COVERING_CATALOG = os.path.join(ROOT, "assets", "avfx_surface_coverings", "manifest.json")
MENUS = (os.path.join(ROOT, "src", "client", "ui", "q2pro-x.menu2"),
         os.path.join(ROOT, "src", "client", "ui", "q2pro-x-mp.menu2"))

_QUOTED = re.compile(r'"(?:[^"\\]|\\.)*"')
_RANGE_TAIL = re.compile(r'\b(cl_avfx[a-z0-9_]*)\b((?:\s+-?\d+(?:\.\d+)?)+)\s*$')


THIN_AXIS_TARGET = 8
_MENU_RANGES = {}


def fill_thin_axis(name, bins, ranges=None):
    """Widen a chaos axis that shipped presets left with only a value or three.

    PO 2026-08-23: "проверь, что в режиме полного Хаоса автоматизируются рандомы
    для параметров плотности, масштаба и тд у материалов поверхностей — это
    важно чтобы делать различную картинку".  The bins are mined from accepted
    presets, so an axis nobody ever varied (brick relief had exactly two values,
    brick scale and crack depth three) could not make a different picture no
    matter how many seeds were rolled.  Where the guided menu gives a real
    range, top such an axis up to THIN_AXIS_TARGET evenly spaced steps of that
    range, KEEPING every value the presets already used.  Axes with no guided
    range are left exactly as they were.
    """
    if ranges is None:
        ranges = _MENU_RANGES
    rng = ranges.get(name)
    if rng is None or len(bins) >= THIN_AXIS_TARGET:
        return bins
    lo, hi = rng
    if not (hi > lo):
        return bins
    prec = max((len(v.split(".")[1]) if "." in v else 0) for v in bins)
    prec = min(max(prec, 2), 3)
    have = {norm(v) for v in bins}
    out = list(bins)
    for i in range(THIN_AXIS_TARGET):
        v = lo + (hi - lo) * i / (THIN_AXIS_TARGET - 1)
        s = ("%.*f" % (prec, v)).rstrip("0").rstrip(".")
        if not s or s == "-0":
            s = "0"
        if norm(s) in have:
            continue
        have.add(norm(s))
        out.append(s)
        if len(out) >= THIN_AXIS_TARGET:
            break
    return out


def read_menu_ranges():
    """cvar -> (min, max) for every `range` widget in the guided menus.

    The guided menu is the authority for what a user may set, so the Full-chaos
    colour ladder is derived from it rather than from a second hand-kept table
    that could drift away from the UI.
    """
    out = {}
    for path in MENUS:
        with io.open(path, encoding="utf-8") as fh:
            for ln in fh:
                if not ln.lstrip().startswith("range"):
                    continue
                m = _RANGE_TAIL.search(_QUOTED.sub("", ln).rstrip())
                if not m:
                    continue
                nums = m.group(2).split()
                if len(nums) >= 3:
                    out.setdefault(m.group(1), (float(nums[-3]), float(nums[-2])))
    return out

# ---------------------------------------------------------------------------
# Exclusions (TZ §6): the generator NEVER resets or assigns these, so no
# recipe/slice may carry them.  Mirrored in C (apg_generator_excluded_name).
# ---------------------------------------------------------------------------
EXCLUDED_PREFIXES = (
    "cl_avfx_surface_materials_drawing",   # map-authored Surface Drawings
    "cl_avfx_surface_volumes",             # map-authored Volumetric Steam/Smoke
    "cl_sp_avfx_",                         # SP interaction/gameplay policy
    "cl_sp_monster_avfx_",                 # SP interaction/gameplay policy
)
# Preset-owned infrastructure/policy names that are not random visual scene
# state.  The generator keeps the user's current values (documented decision).
EXCLUDED_EXACT = {
    "cl_avfx_backend",                # AVFX renderer backend selection
    "cl_avfx_weather_renderer",       # weather renderer backend selection
    "cl_avfx_cpu_affinity",           # worker thread policy
    "cl_avfx_cpu_ecores",
    "cl_avfx_cpu_workers",
    "cl_avfx_competitive_limit",      # competitive gameplay policy
    "cl_avfx_multiplayer",            # multiplayer policy master
    "cl_avfx_demo",                   # demo policy master
    "cl_avfx_overlay_path",           # perf overlay routing
    "cl_avfx_no_contact_hurt_dmg",    # SP damage semantics
    "cl_avfx_no_preset_bootstrap_mode",  # startup bootstrap machinery
    "cl_avfx_coverage_update_hz",     # fixed update-rate infrastructure
}

def excluded(name):
    if name in EXCLUDED_EXACT:
        return True
    return any(name.startswith(p) for p in EXCLUDED_PREFIXES)

# ---------------------------------------------------------------------------
# Family scopes for theme slices (curated).  A slice takes ONLY the rows of
# its source preset whose name starts with one of the scope prefixes (or is
# an exact scope name), minus exclusions and minus reflection names unless
# the slice itself is the reflection family.
# ---------------------------------------------------------------------------
CELESTIAL = (
    "cl_avfx_stars", "cl_avfx_constellation", "cl_avfx_planets",
    "cl_avfx_planet_", "cl_avfx_moon", "cl_avfx_sun", "cl_avfx_earth",
    "cl_avfx_meteor", "cl_avfx_comet", "cl_avfx_spaceships",
)
SKYDOME = ("cl_avfx_sky_",)
VOLFOG = ("cl_avfx_volfog",)
VOLCLOUDS = ("cl_avfx_volclouds",)
BLACKHOLE = ("cl_avfx_blackhole",)
SURFACES = (
    "cl_avfx_surface_materials",   # minus drawing via excluded()
    "cl_avfx_surface_objects", "cl_avfx_surface_grass",
    "cl_avfx_surface_coverings",
)
ADM_AESTHETIC = ("cl_avfx_ash_", "cl_avfx_dust_", "cl_avfx_mist_")

# PO quality correction (TZ 2026-08-22 §4): ORDINARY water/puddle/scene/
# model/SSR reflections are eligible at Ultra AND Extra; only the separate
# Mirror Surfaces system stays Extra-only.
ORDINARY_REFLECTION_PREFIXES = (
    "cl_avfx_rain_puddle_model_reflection",
    "cl_avfx_rain_puddle_scene_reflection",
    "cl_avfx_rain_puddle_reflection_",
    "cl_avfx_water_model_reflection",
    "cl_avfx_water_scene_reflection",
    "cl_avfx_water_reflection_",
)
MIRROR_PREFIXES = ("cl_avfx_surface_mirror",)
REFLECTION_PREFIXES = ORDINARY_REFLECTION_PREFIXES + MIRROR_PREFIXES

def is_reflection(name):
    return any(name.startswith(p) for p in REFLECTION_PREFIXES)

def is_mirror(name):
    return any(name.startswith(p) for p in MIRROR_PREFIXES)

# Global identity/chassis keys never ride inside a theme slice.
GLOBAL_KEYS = {
    "cl_avfx", "cl_avfx_preset", "cl_avfx_air_profile",
    "cl_avfx_air_density_scale", "cl_avfx_air_alpha_scale",
    "cl_avfx_quality", "cl_avfx_density", "cl_avfx_alpha", "cl_avfx_size",
    "cl_avfx_speed", "cl_avfx_height", "cl_avfx_radius",
    "cl_avfx_particle_multiplier", "cl_avfx_render_lod",
    "cl_avfx_render_lod_wu", "cl_avfx_weather_level",
    "cl_avfx_storm", "cl_avfx_storm_density",
    "cl_avfx_wind_x", "cl_avfx_wind_y",
}

# Chassis: the accepted global performance knobs a tier recipe carries; reused
# by the Ash/Dust/Mist identities that have no dedicated shipped tier presets.
CHASSIS_KEYS = (
    "cl_avfx_quality", "cl_avfx_density", "cl_avfx_alpha", "cl_avfx_size",
    "cl_avfx_height", "cl_avfx_radius", "cl_avfx_particle_multiplier",
    "cl_avfx_render_lod", "cl_avfx_render_lod_wu",
)

# ---------------------------------------------------------------------------
# Catalog rows.  kind: recipe (full weather delta) / chassis (global knobs
# only) / slice (family-scoped theme overlay).
# Tiers: 0=UltraPerf 1=Perf 2=Balanced 3=Quality 4=Ultra 5=Extra.
# ---------------------------------------------------------------------------
TIER_FILES = {  # identity -> tier -> source cfg
    "rain":      {0: "v_p_r_up.cfg", 1: "v_p_r_p.cfg", 2: "v_p_r_b.cfg",
                  3: "v_p_r_q.cfg", 4: "v_p_r_u.cfg", 5: "v_p_r_e.cfg"},
    "rainstorm": {0: "v_p_rs_up.cfg", 1: "v_p_rs_p.cfg", 2: "v_p_rs_b.cfg",
                  3: "v_p_rs_q.cfg", 4: "v_p_rs_u.cfg", 5: "v_p_rs_e.cfg"},
    "snow":      {0: "v_p_s_up.cfg", 1: "v_p_s_p.cfg", 2: "v_p_s_b.cfg",
                  3: "v_p_s_q.cfg", 4: "v_p_s_u.cfg", 5: "v_p_s_e.cfg"},
}

# Theme slices: (row_id, scope_tuple(s), source cfg, tier_min, cost)
# Costs are curated performance points consumed against the tier budget.
SLICES = [
    # celestial sky themes (space presets; celestial+sky+volfog scope)
    ("sky_stars",        CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_ss.cfg",  0, 8),
    ("sky_stars_moon",   CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_smm.cfg", 1, 14),
    ("sky_full_space",   CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_f.cfg",   2, 24),
    ("sky_foggy_space",  CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_fg.cfg",  2, 26),
    ("sky_blue_nebula",  CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_bn.cfg",  2, 24),
    ("sky_sunny",        CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_sun.cfg", 1, 16),
    ("sky_red_space",    CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_r.cfg",   2, 24),
    ("sky_green_space",  CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_g.cfg",   2, 24),
    ("sky_mystic",       CELESTIAL + SKYDOME + VOLFOG, "v_p_sp_m.cfg",   2, 26),
    # black hole rides on top of a sky theme (own family)
    ("black_hole",       BLACKHOLE + VOLFOG,           "v_p_sp_bh.cfg",  4, 60),
    # volumetric cloud stacks
    ("clouds_summer",    VOLCLOUDS,                    "v_p_sky_su.cfg", 2, 30),
    ("clouds_grass_house", VOLCLOUDS,                  "v_p_sf_gh.cfg",  2, 34),
    ("clouds_godrays_haze", VOLCLOUDS,                 "v_p_x_grh.cfg",  2, 30),
    # surface material/object/grass themes
    ("surf_grass_cosmos",   SURFACES, "v_p_sf_gc.cfg", 2, 30),
    ("surf_grass_house",    SURFACES, "v_p_sf_gh.cfg", 2, 34),
    ("surf_weathered",      SURFACES, "v_p_sf_wt.cfg", 2, 26),
    ("surf_ancient",        SURFACES, "v_p_sf_aw.cfg", 3, 34),
    ("surf_serpent",        SURFACES, "v_p_sf_sk.cfg", 3, 34),
    ("surf_egyptian",       SURFACES, "v_p_sf_eh.cfg", 3, 34),
    ("surf_frost",          SURFACES, "v_p_sf_mz.cfg", 3, 34),
    ("surf_brick_mayhem",   SURFACES, "v_p_sf_bm.cfg", 2, 26),
    ("surf_curvy_brick",    SURFACES, "v_p_sf_cb.cfg", 2, 26),
    ("surf_acid_brick",     SURFACES, "v_p_sf_ab.cfg", 2, 26),
    ("surf_wet_spiders",    SURFACES, "v_p_sf_ws.cfg", 3, 40),
    ("surf_fantasy",        SURFACES, "v_p_sf_fw.cfg", 3, 40),
    ("surf_living_world",   SURFACES, "v_p_lw_e.cfg",  4, 55),
    # ash/dust/mist aesthetic palettes (identity variants)
    ("adm_cold_ash",     ADM_AESTHETIC, "v_p_x_ca.cfg",  0, 0),
    ("adm_haze",         ADM_AESTHETIC, "v_p_x_grh.cfg", 0, 0),
    # ordinary reflections — Ultra and Extra (PO correction 2026-08-22);
    # values verbatim from the accepted Rain Extra preset
    ("refl_ordinary",    ORDINARY_REFLECTION_PREFIXES, "v_p_r_e.cfg", 4, 40),
    # Mirror Hell — Extra Quality ONLY.  Deliberately keeps the ORIGINAL
    # combined scope (mirror system + the mh_xq ordinary reflections): the
    # accepted Reasonable planner picked exactly this row, and the golden
    # vectors pin its byte content; ordinary rows are legal at Extra anyway.
    ("refl_mirror_hell", REFLECTION_PREFIXES, "v_p_mh_xq.cfg", 5, 80),
]

SET_RE = re.compile(r'^set\s+(\S+)\s+"(.*)"\s*$')

# ---------------------------------------------------------------------------
# Full Chaos (TZ 2026-08-22 §5/§6.2): typed appearance domains.
#
# A DOMAIN axis is a writer-owned cvar whose Full-chaos values are the sorted
# set of DISTINCT values that the accepted shipped presets actually use
# (reviewed by shipping), optionally widened by an explicitly curated bin
# list.  An axis whose accepted value set is degenerate (a single value) is
# NOT a domain unless curated — that is the anti-fake rule: variation must
# come from materially used values, never from invisible numeric jitter.
#
# Families are keyed by the menu selector families.  Names matching a family
# prefix are captured automatically MINUS the visual-only filters below.
# ---------------------------------------------------------------------------
FAMILY_PREFIXES = {
    "rain":      ("cl_avfx_rain_drop", "cl_avfx_rain_drops", "cl_avfx_rain_realistic",
                  "cl_avfx_rain_ripple", "cl_avfx_rain_splash", "cl_avfx_rain_on_eyes",
                  "cl_avfx_rain_water_", "cl_avfx_rain_gpu_debris", "cl_avfx_wind_",
                  "cl_avfx_size", "cl_avfx_speed", "cl_avfx_alpha", "cl_avfx_density"),
    "snow":      ("cl_avfx_snow_",),
    "adm":       ("cl_avfx_ash_", "cl_avfx_dust_", "cl_avfx_mist_",
                  "cl_avfx_air_density_scale", "cl_avfx_air_alpha_scale"),
    "sky":       ("cl_avfx_sky_",),
    "stars":     ("cl_avfx_stars_", "cl_avfx_constellation"),
    "sun":       ("cl_avfx_sun_",),
    "moon":      ("cl_avfx_moon_",),
    "planets":   ("cl_avfx_planets_", "cl_avfx_planet_", "cl_avfx_earth_"),
    "meteors":   ("cl_avfx_meteor_", "cl_avfx_meteor_impact_"),
    "comets":    ("cl_avfx_comet_",),
    "ships":     ("cl_avfx_spaceships_",),
    "blackhole": ("cl_avfx_blackhole_",),
    "lightning": ("cl_avfx_lightning_", "cl_avfx_storm_density"),
    "volfog":    ("cl_avfx_volfog_",),
    "volclouds": ("cl_avfx_volclouds_",),
    "grass":     ("cl_avfx_surface_grass_",),
    # Corrective 2026-08-22: per-variant material families so a disabled
    # variant's children NEVER vary (exact dormant-child gating), and the
    # wall/floor covering layers are gated by the Coverings selector.
    "mold":      ("cl_avfx_surface_materials_mold_",),
    "brick":     ("cl_avfx_surface_materials_brick_",),
    "cracks":    ("cl_avfx_surface_materials_cracks_",),
    "greenery":  ("cl_avfx_surface_materials_greenery_",),
    "wallwater": ("cl_avfx_surface_materials_wall_water_",),
    "floorcov":  ("cl_avfx_surface_materials_floor_surfaces_",),
    "wallcov":   ("cl_avfx_surface_materials_wall_surfaces_",),
    "surfall":   ("cl_avfx_surface_materials_seed",
                  "cl_avfx_surface_materials_coverings_order"),
    "wildlife":  ("cl_avfx_surface_materials_crawlers_",),
    "water":     ("cl_avfx_water_", "cl_avfx_lava_"),
    "puddles":   ("cl_avfx_rain_puddle_",),
    # Q2PRO-X 1.6 SPRGB-1: the ordinary-AVFX particle COLOUR families.
    # They are not gated by a weather/celestial selector - the particle stream
    # they colour belongs to an effect that is switched elsewhere - so the
    # family is always available in Full chaos and only the COLOUR is rolled.
    "particles": ("cl_avfx_particle_rgb_",),
}

# Masters the PLANNER itself decides (stages 5/7/9/11).  They must never be
# chaos domains: the Full overlay re-rolling them silently disabled families
# the user explicitly requested (Codex visual-diversity review B3).
MASTER_NAMES = {
    "cl_avfx_surface_ivy", "cl_avfx_surface_ferns",
    "cl_avfx_surface_rubble", "cl_avfx_surface_soil", "cl_avfx_surface_leaves",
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
}

# Names inside family prefixes that must NEVER become chaos domains:
# gameplay/contact/damage/audio/blood policy, engine-computed markers,
# reflection axes (owned by the tier reflection policy), stress/infra knobs.
DOMAIN_NAME_FILTERS = (
    "_audio", "_blood", "_contact_", "audio_", "cl_avfx_snow_gpu_material_min_fill_effective",
    "cl_avfx_snow_gpu_pom_grow_effective", "cl_avfx_snow_wall_fill_eff",
    "cl_avfx_sun_manual_hour_control",
    "_reflection", "cl_avfx_surface_mirror",
    "_interact_monsters", "_interact_player",
)

# Q2PRO-X 1.6 SPRGB-1 narrow exception.  The broad "_blood" filter exists to
# keep gameplay/damage/contact policy out of the generator; it must not swallow
# `cl_avfx_particle_rgb_wildlife_blood_*`, which is an ordinary-AVFX PARTICLE
# COLOUR the PO explicitly asked to include in Full chaos.  The exception is
# scoped to that exact prefix, and Contact is rejected before it.
PARTICLE_COLOUR_PREFIX = "cl_avfx_particle_rgb_"
PARTICLE_ENABLE_PREFIX = "cl_avfx_particle_"
CONTACT_PREFIX = "cl_avfx_contact"

# Full-Chaos palettes whose RGB is inert until an adjacent Custom toggle is on.
# The particle prefix is handled generically below; this table is deliberately
# exact so another ordinary AVFX colour cannot silently acquire forced-Custom
# or signature semantics merely because its name happens to look similar.
FORCED_CUSTOM_PALETTES = {
    "cl_avfx_meteor_impact_color_": "meteors",
    "cl_avfx_meteor_color_": "meteors",
    "cl_avfx_comet_color_": "comets",
}

# Full-Chaos scalar companions that must land on one exact, visible value.
# Keep the forced value FIRST in the generated domain: tier bin caps always
# retain index zero, while the registration default remains identified at its
# later index and Reasonable never consumes Full-Chaos domains at all.
FORCED_FULL_CHAOS_DOMAIN_VALUES = {
    "cl_avfx_meteor_impact_color_variation": ("meteors", "1.000000"),
    "cl_avfx_meteor_color_variation": ("meteors", "1.000000"),
    "cl_avfx_comet_color_variation": ("comets", "1.000000"),
}


def domain_filtered(name):
    if name.startswith(CONTACT_PREFIX):
        return True            # Player Contact never enters the generator
    if name.startswith(PARTICLE_COLOUR_PREFIX):
        return False           # the narrow colour exception
    # The particle family ENABLE switches are never chaos axes: the PO asked
    # for colour chaos, not for a particle stream to vanish at random.
    if name.startswith(PARTICLE_ENABLE_PREFIX) and name.endswith("_enable"):
        return True
    return any(f in name for f in DOMAIN_NAME_FILTERS)

# Curated widening for axes the TZ names as required but whose accepted value
# sets are too narrow.  Every value below is a reviewed safe point taken from
# the menu's guided steps (never a stress maximum).
# Every value below verified against the guided menu range of its axis
# (q2pro-x.menu2) and centered on the registration default — reviewed safe
# points, never stress maxima.
CURATED_EXTRA_BINS = {
    "cl_avfx_wind_x":                  ["-32", "-16", "0", "16", "32"],   # menu -512..512, default 32
    "cl_avfx_wind_y":                  ["-16", "-8", "0", "8", "16"],     # menu -512..512, default 8
    "cl_avfx_sky_cloud_intensity":     ["0.30", "0.55", "0.70", "0.90"],  # menu 0..1
    "cl_avfx_sky_cloud_speed":         ["1.0", "2.1", "3.0", "4.0"],      # menu 0..4
    "cl_avfx_surface_grass_height":    ["12", "18", "22", "28", "36"],    # menu 1..128, default 22
    "cl_avfx_surface_grass_width":     ["2.0", "2.5", "3.0", "4.0"],      # menu 0.25..16, default 3
    "cl_avfx_surface_grass_color_variation": ["0.10", "0.25", "0.35", "0.50"],  # menu 0..1
    "cl_avfx_surface_grass_wind_strength":   ["0.35", "0.55", "0.85", "1.20"],  # menu 0..2

    # ---- corrective 2026-08-22 (Codex visual-diversity review C2/C3) ----
    # Floor/wall coverings: full placement/form/motion bundles (menu ranges
    # in q2pro-x.menu2; every bin a guided step, centered on the default).
    "cl_avfx_surface_materials_floor_surfaces_coverage":          ["0.45", "0.60", "0.75", "0.85", "0.95"],  # 0..1 def .85
    "cl_avfx_surface_materials_floor_surfaces_coverage_softness": ["0.10", "0.25", "0.45", "0.70"],          # .01..1 def .25
    "cl_avfx_surface_materials_floor_surfaces_distribution":      ["0", "1", "2", "3", "4", "5", "6"],       # pairs 0..6 def 1
    "cl_avfx_surface_materials_floor_surfaces_distribution_direction": ["-135", "-90", "-45", "0", "45", "90", "135"],  # -180..180
    "cl_avfx_surface_materials_floor_surfaces_distribution_reach":     ["0.35", "0.55", "0.70", "0.90"],     # 0..1 def .7
    "cl_avfx_surface_materials_floor_surfaces_distribution_softness":  ["0.10", "0.25", "0.45", "0.70"],     # .01..1 def .25
    "cl_avfx_surface_materials_floor_surfaces_walls":             ["0", "1"],                                # lane toggle
    "cl_avfx_surface_materials_floor_surfaces_motion_direction":  ["-135", "-90", "-45", "0", "45", "90", "135"],
    "cl_avfx_surface_materials_floor_surfaces_motion_mode":       ["0", "1", "2", "3", "4"],                 # pairs 0..4
    "cl_avfx_surface_materials_floor_surfaces_motion_scale":      ["0.5", "0.75", "1", "1.5", "2.5"],        # .125..8 def 1
    "cl_avfx_surface_materials_floor_surfaces_motion_speed":      ["0.25", "0.6", "1", "1.6", "2.4"],        # 0..4 def 1
    "cl_avfx_surface_materials_floor_surfaces_motion_strength":   ["0", "0.15", "0.35", "0.6", "1.0"],       # 0..2 def 0
    "cl_avfx_surface_materials_floor_surfaces_motion_turbulence": ["0.10", "0.30", "0.55", "0.80"],          # 0..1 def .3
    "cl_avfx_surface_materials_floor_surfaces_rotation":          ["-135", "-90", "-45", "0", "45", "90", "135"],
    "cl_avfx_surface_materials_floor_surfaces_roughness":         ["0.5", "0.8", "1", "1.3", "1.7"],         # 0..2 def 1
    "cl_avfx_surface_materials_floor_surfaces_scale":             ["0.4", "0.65", "1", "1.6", "2.6"],        # .125..8 def 1
    "cl_avfx_surface_materials_floor_surfaces_stretch":           ["0.6", "0.8", "1", "1.4", "2.0"],         # .25..4 def 1
    "cl_avfx_surface_materials_wall_surfaces_coverage_softness":  ["0.10", "0.25", "0.45", "0.70"],
    "cl_avfx_surface_materials_wall_surfaces_distribution":       ["0", "1", "2", "3", "4", "5", "6"],
    "cl_avfx_surface_materials_wall_surfaces_distribution_direction": ["-135", "-90", "-45", "0", "45", "90", "135"],
    "cl_avfx_surface_materials_wall_surfaces_distribution_reach":     ["0.35", "0.55", "0.70", "0.90"],
    "cl_avfx_surface_materials_wall_surfaces_distribution_scale":     ["0.5", "0.75", "1", "1.5", "2.5"],
    "cl_avfx_surface_materials_wall_surfaces_distribution_softness":  ["0.10", "0.25", "0.45", "0.70"],
    "cl_avfx_surface_materials_wall_surfaces_floors":             ["0", "1"],                                # lane toggle
    "cl_avfx_surface_materials_wall_surfaces_motion_direction":   ["-135", "-90", "-45", "0", "45", "90", "135"],
    "cl_avfx_surface_materials_wall_surfaces_motion_scale":       ["0.5", "0.75", "1", "1.5", "2.5"],
    "cl_avfx_surface_materials_wall_surfaces_motion_speed":       ["0.25", "0.6", "1", "1.6", "2.4"],
    "cl_avfx_surface_materials_wall_surfaces_motion_strength":    ["0", "0.15", "0.35", "0.6", "1.0"],
    "cl_avfx_surface_materials_wall_surfaces_motion_turbulence":  ["0.10", "0.30", "0.55", "0.80"],
    "cl_avfx_surface_materials_wall_surfaces_rotation":           ["-135", "-90", "-45", "0", "45", "90", "135"],
    "cl_avfx_surface_materials_wall_surfaces_roughness":          ["0.5", "0.8", "1", "1.3", "1.7"],
    "cl_avfx_surface_materials_wall_surfaces_scale":              ["0.4", "0.65", "1", "1.6", "2.6"],
    "cl_avfx_surface_materials_wall_surfaces_stretch":            ["0.6", "0.8", "1", "1.4", "2.0"],
    # Cracks/brick/mold wall placement (Codex B3: form/placement was frozen)
    "cl_avfx_surface_materials_cracks_walls":             ["0", "1"],
    "cl_avfx_surface_materials_cracks_wall_distribution": ["0", "1"],       # pairs 0..1
    "cl_avfx_surface_materials_cracks_wall_fade":         ["0.08", "0.18", "0.35", "0.60"],  # .01..1 def .18
    "cl_avfx_surface_materials_cracks_wall_height":       ["0.30", "0.50", "0.70", "0.90"],  # 0..1 def .7
    "cl_avfx_surface_materials_brick_walls":              ["0", "1"],
    "cl_avfx_surface_materials_mold_wall_height":         ["0.25", "0.45", "0.65", "0.85"],  # 0..1 def .45
    # Shared surface placement identity (any int is a valid seed; distinct
    # seeds = distinct deterministic placements of the same style)
    "cl_avfx_surface_materials_seed": ["1337", "4211", "9601", "17777", "24030", "31415", "40961", "52889"],
    "cl_avfx_surface_materials_coverings_order": ["0", "1"],                # pairs 0..1
    # Grass lighting response strengths (menu 0..2)
    "cl_avfx_surface_grass_light_celestial_strength": ["0.6", "0.9", "1.2", "1.6"],   # def 1.2
    "cl_avfx_surface_grass_light_dynamic_strength":   ["0.5", "0.8", "1.0", "1.5"],   # def 1
    "cl_avfx_surface_grass_light_emissive_strength":  ["0.5", "0.8", "1.0", "1.5"],   # def 1
    "cl_avfx_surface_grass_light_lightning_strength": ["0.5", "0.8", "1.0", "1.5"],   # def 1
    "cl_avfx_surface_grass_light_local_lift":         ["0.5", "0.8", "1.0", "1.4"],   # def 1
    # Stars / sky orientation and composition (Codex B4)
    "cl_avfx_stars_background_mode":  ["0", "1", "2"],                      # pairs, def 2
    "cl_avfx_stars_brightness":       ["1.2", "1.8", "2.4", "3.0"],         # 0..3 def 3
    "cl_avfx_stars_milky_way":        ["0", "1"],
    "cl_avfx_stars_real_catalog":     ["0", "1"],
    "cl_avfx_stars_real_color":       ["0", "1"],
    "cl_avfx_stars_yaw":              ["-120", "-60", "0", "60", "120", "180"],  # -360..360
    "cl_avfx_stars_pitch":            ["-30", "-15", "0", "15", "30"],      # -90..90
    "cl_avfx_stars_roll":             ["-90", "-45", "0", "45", "90"],      # -180..180
    "cl_avfx_stars_bloom":            ["0", "1"],
    "cl_avfx_constellations_real":    ["0", "1"],
    "cl_avfx_sun_godrays_cloud_beams":          ["0", "1"],
    "cl_avfx_sun_godrays_cloud_beams_softness": ["0.20", "0.45", "0.70"],   # 0..1 def .45
    "cl_avfx_moon_rotation_pitch":       ["-60", "-30", "0", "30", "60"],   # -180..180
    "cl_avfx_moon_rotation_roll":        ["-60", "-30", "0", "30", "60"],
    "cl_avfx_moon_rotation_yaw":         ["-120", "-60", "0", "60", "120", "180"],
    "cl_avfx_moon_rotation_pitch_speed": ["-0.3", "-0.1", "0", "0.1", "0.3"],  # -10..10, slow drift only
    "cl_avfx_earth_phase":               ["0.25", "0.50", "0.75", "1.0"],   # 0..1 def 1
    "cl_avfx_earth_rotation_yaw":        ["-120", "-60", "0", "60", "120", "180"],
    "cl_avfx_earth_rotation_roll_speed": ["-0.2", "0", "0.1", "0.2"],       # slow drift only
    "cl_avfx_earth_dark_side_visibility": ["0.4", "0.7", "1.0"],            # 0..1 def 1
    "cl_avfx_earth_halo_alpha":          ["0.5", "0.75", "1.0"],            # 0..1 def 1
    "cl_avfx_earth_sky_brightness":      ["0.6", "0.8", "1.0"],             # 0..1 def 1
    "cl_avfx_planet_jupiter_lat": ["-6", "-3", "0", "3", "6"],              # -10..10
    "cl_avfx_planet_jupiter_lon": ["0", "45", "90", "135", "180", "225", "270", "315"],
    "cl_avfx_planet_mars_lat":    ["-6", "-3", "0", "3", "6"],
    "cl_avfx_planet_mars_lon":    ["0", "45", "90", "135", "180", "225", "270", "315"],
    "cl_avfx_planet_mercury_lat": ["-6", "-3", "0", "3", "6"],
    "cl_avfx_planet_mercury_lon": ["0", "45", "90", "135", "180", "225", "270", "315"],
    "cl_avfx_planet_saturn_lat":  ["-6", "-3", "0", "3", "6"],
    "cl_avfx_planet_saturn_lon":  ["0", "45", "90", "135", "180", "225", "270", "315"],
    "cl_avfx_planet_venus_lat":   ["-6", "-3", "0", "3", "6"],
    "cl_avfx_planet_venus_lon":   ["0", "45", "90", "135", "180", "225", "270", "315"],
    # Comets / spaceships / meteors visual axes
    "cl_avfx_comet_rate":     ["0.5", "1.0", "1.5", "2.0"],                 # 0..2 def 2
    "cl_avfx_comet_ion_tail":  ["0", "1"],
    "cl_avfx_comet_dust_tail": ["0", "1"],
    "cl_avfx_spaceships_model": ["0", "1", "2", "3"],                       # pairs
    "cl_avfx_spaceships_scale": ["1.0", "1.5", "2.0", "3.0", "4.5"],        # .25..20 def 2
    "cl_avfx_spaceships_size_variation": ["0.20", "0.45", "0.70"],          # 0..1 def .45
    "cl_avfx_spaceships_arc_height":     ["0.30", "0.55", "0.80"],          # 0..1 def .55
    "cl_avfx_spaceships_weave_frequency": ["1.0", "2.0", "3.0", "4.0"],     # .25..8 def 2
    "cl_avfx_meteor_impact_shimmer":      ["0", "1"],
    "cl_avfx_meteor_impact_tail":         ["0", "1"],
    "cl_avfx_meteor_impact_tail_density": ["1.0", "2.0", "3.0"],            # 0..3 def 3
    "cl_avfx_meteor_impact_shatter":      ["0", "1"],
    # Black hole structure/appearance (Codex B4)
    "cl_avfx_blackhole_disk":        ["0", "1"],
    "cl_avfx_blackhole_lensing":     ["0", "1"],
    "cl_avfx_blackhole_streams":     ["0", "1"],
    "cl_avfx_blackhole_photon_ring": ["0", "1"],
    "cl_avfx_blackhole_doppler":     ["0", "1"],
    "cl_avfx_blackhole_bloom":       ["0", "1"],
    "cl_avfx_blackhole_emissive_peak":         ["0.6", "1.0", "1.6", "2.4"],  # 0..4 def 1
    "cl_avfx_blackhole_consume_stream_density": ["0.5", "0.8", "1.0", "1.4"], # .1..2 def 1
    "cl_avfx_blackhole_surface_rock_size":     ["0.6", "1.0", "1.5", "2.0"],  # .25..3 def 1
    "cl_avfx_blackhole_surface_speed":         ["0.5", "1.0", "1.6", "2.4"],  # .25..4 def 1
    "cl_avfx_blackhole_surface_turbulence":    ["0.4", "1.0", "1.8"],         # 0..3 def 1
    # Lightning appearance (Codex B4)
    "cl_avfx_lightning_bloom_intensity":   ["2.5", "3.5", "4.5", "5.0"],    # 0..5 def 5
    "cl_avfx_lightning_bloom_afterglow":   ["0.25", "0.55", "0.85"],        # 0..1 def .55
    "cl_avfx_lightning_bloom_layers":      ["2", "3", "4", "5"],            # 1..5 def 4
    "cl_avfx_lightning_branch_decay":      ["0.45", "0.55", "0.62", "0.72", "0.82"],  # .35...85 def .62
    "cl_avfx_lightning_cloud_illum_intensity": ["2.5", "3.5", "5.0"],       # 0..5 def 5
    "cl_avfx_lightning_cloud_illum_afterglow": ["0.5", "0.75", "1.0"],      # 0..1 def 1
    "cl_avfx_lightning_sky_flash_coverage":  ["0.60", "0.90", "1.15", "1.60", "2.20"],  # .25..4 def 1.15
    "cl_avfx_lightning_sky_flash_tint":      ["0.35", "0.65", "0.90"],      # 0..1 def .65
    "cl_avfx_lightning_sky_flash_afterglow": ["0.10", "0.25", "0.50"],      # 0..1 def .25
    "cl_avfx_lightning_surface_arc_density": ["0.80", "1.20", "1.65", "2.20"],  # 0..3 def 1.65
    "cl_avfx_lightning_surface_arc_radius":  ["96", "128", "160", "224"],   # 16..256 def 160
    "cl_avfx_lightning_local_surface_radius":  ["400", "800", "1400", "2200"],  # 64..4096 def 800
    "cl_avfx_lightning_local_surface_falloff": ["0.6", "1.0", "1.6"],       # .25..4 def 1
    "cl_avfx_lightning_glow":       ["2.5", "3.5", "4.5", "5.0"],           # 0..5 def 5
    "cl_avfx_lightning_peak_ratio": ["0.5", "0.65", "0.8"],                 # .1...8 def .8
    "cl_avfx_lightning_water_react_amount": ["1.2", "2.0", "2.7"],          # 0..3 def 2.7
    # Volumetric fog / clouds structure (Codex B4)
    "cl_avfx_volfog_noise_scale": ["2.4", "3.8", "5.45", "7.0"],            # .05..8 def 5.45
    "cl_avfx_volfog_wind_speed":  ["3", "6", "10"],                         # 0..10 def 10
    "cl_avfx_volfog_sun_scatter":       ["0", "1"],
    "cl_avfx_volfog_moon_scatter":      ["0", "1"],
    "cl_avfx_volfog_lightning_scatter": ["0", "1"],
    "cl_avfx_volfog_seed": ["3733", "9214", "17761", "24030", "31883", "45151", "52667", "61423"],  # menu 0..65535
    "cl_avfx_volclouds_layers":      ["0", "1"],                            # whole-sphere vs layered model
    "cl_avfx_volclouds_layer_count": ["1", "2", "3"],                       # 1..3 def 3
    "cl_avfx_volclouds_l1_enable": ["0", "1"],
    "cl_avfx_volclouds_l2_enable": ["0", "1"],
    "cl_avfx_volclouds_l3_enable": ["0", "1"],
    "cl_avfx_volclouds_l1_wind_speed": ["0.4", "1.0", "1.8", "2.8"],        # 0..5 def 1
    "cl_avfx_volclouds_l2_height": ["0.30", "0.55", "0.90", "1.30"],        # 0..2 def .55
    "cl_avfx_volclouds_l2_scale":  ["1.0", "1.5", "1.85", "2.6"],           # .1..4 def 1.85
    "cl_avfx_volclouds_l3_scale":  ["1.6", "2.2", "2.7", "3.4"],            # .1..4 def 2.7
    # Water / lava appearance (Codex B4)
    "cl_avfx_water_deep_mix":    ["0.5", "0.75", "1.0"],                    # 0..1 def 1
    "cl_avfx_water_depth_color": ["0", "1"],
    "cl_avfx_water_foam":        ["0", "1"],
    "cl_avfx_water_ripples":     ["0", "1"],
    "cl_avfx_water_shore_foam_intensity": ["0.7", "1.0", "1.35", "1.8"],    # 0..2 def 1.35
    "cl_avfx_water_shore_foam_noise":     ["0", "0.3", "0.6"],              # 0..1 def 0
    "cl_avfx_water_shore_foam_speed":     ["1.2", "2.0", "3.0"],            # 0..3 def 3
    "cl_avfx_water_shore_mix":            ["0.25", "0.5", "0.8"],           # 0..1 def .5
    "cl_avfx_water_celestial_lighting":   ["0", "1"],
    "cl_avfx_lava_steam_alpha": ["0.5", "0.75", "1.0"],                     # 0..1 def 1
    "cl_avfx_lava_steam_size":  ["0.25", "0.4", "0.7", "1.1"],              # .1..2 def .4
    # Ash / rain / sky / snow appearance leftovers (Codex B2/B4)
    "cl_avfx_ash_ember_glow": ["0", "1"],
    "cl_avfx_ash_sprites":    ["0", "1"],
    "cl_avfx_rain_puddle_dust": ["1.0", "2.0", "3.0"],                      # 0..3 def 3
    "cl_avfx_rain_water_contact_bubble_size": ["0.35", "0.55", "0.85", "1.30"],  # .1..5 def .55
    "cl_avfx_sky_blue_cloud_preserve": ["0.5", "0.8", "1.0"],               # 0..1 def 1
    "cl_avfx_sky_blue_storm_morph":    ["0.5", "0.8", "1.0"],               # 0..1 def 1
    "cl_avfx_snow_flakes_3d_crossed": ["0", "1"],
    "cl_avfx_snow_flakes_3d_tumble":  ["0", "1"],
    "cl_avfx_snow_accum_alpha":    ["0.6", "0.8", "1.0"],                   # 0..1 def 1
    "cl_avfx_snow_accum_max_size": ["1.5", "2.5", "4.0"],                   # .04..4 def 4
    "cl_avfx_snow_footprint_strength":  ["0.25", "0.5", "0.8"],             # 0..1 def .5
    "cl_avfx_snow_footprint_fade_rate": ["6", "12", "20"],                  # .1..20 def 20
    "cl_avfx_snow_wall_smear_clump_scale": ["1.2", "2.0", "3.0"],           # .3..3 def 3
    "cl_avfx_snow_wall_smear_noise": ["0", "1"],
}

# Curated coherent palette tuples (r, g, b) merged with the observed shipped
# tuples.  Keyed by palette base (the shared name prefix ending in '_').
# Tint palettes are multiplier-space around the neutral default (menu 0..3);
# emissive palettes stay inside their 0..2 menu ranges.  Codex C2 requires
# the four primary surface palettes to hold >= 6 materially distinct tuples.
CURATED_PALETTE_TUPLES = {
    # floor coverings: no shipped preset ever tinted them -> curated set
    "cl_avfx_surface_materials_floor_surfaces_tint_": [
        ("1.15", "0.95", "0.72"),   # warm sandstone
        ("0.72", "0.82", "1.05"),   # cool slate
        ("0.75", "1.05", "0.68"),   # mossy
        ("1.20", "0.78", "0.55"),   # rust
        ("0.95", "0.78", "1.15"),   # violet dusk
        ("0.65", "1.00", "0.95"),   # teal patina
        ("1.10", "1.08", "0.95"),   # pale bone
        ("0.80", "0.62", "0.50"),   # deep umber
    ],
    "cl_avfx_surface_materials_wall_surfaces_tint_": [
        ("1.15", "0.95", "0.72"),
        ("0.72", "0.82", "1.05"),
        ("0.75", "1.05", "0.68"),
        ("1.20", "0.78", "0.55"),
        ("0.95", "0.78", "1.15"),
        ("0.65", "1.00", "0.95"),
        ("1.10", "1.08", "0.95"),
        ("0.80", "0.62", "0.50"),
    ],
    "cl_avfx_surface_materials_brick_tint_": [
        ("1.20", "0.80", "0.60"),   # fired clay
        ("0.85", "0.90", "1.05"),   # grey-blue block
        ("0.95", "1.05", "0.75"),   # lichen-worn
    ],
    "cl_avfx_surface_materials_crawlers_tint_": [
        ("0.80", "1.00", "0.70"),   # green-backed
        ("1.05", "0.85", "0.60"),   # amber shell
        ("0.75", "0.80", "1.05"),   # blue-grey
    ],
    "cl_avfx_spaceships_color_": [
        ("1.00", "0.85", "0.55"),   # warm hull lights
        ("0.55", "0.80", "1.00"),   # ion blue
        ("0.75", "1.00", "0.70"),   # green nav
        ("1.00", "0.60", "0.70"),   # red-rose
        ("0.85", "0.75", "1.00"),   # violet
    ],
    "cl_avfx_blackhole_jet_color_": [                       # def .32/.62/1.0
        ("0.90", "0.35", "1.00"),   # violet jet
        ("1.00", "0.55", "0.20"),   # amber jet
        ("0.25", "1.00", "0.75"),   # teal jet
        ("1.00", "0.25", "0.30"),   # crimson jet
    ],
    "cl_avfx_blackhole_photon_color_": [                    # def 1.0/.82/.55
        ("0.60", "0.80", "1.00"),
        ("1.00", "0.45", "0.85"),
        ("0.55", "1.00", "0.60"),
    ],
    "cl_avfx_blackhole_stream_color_": [                    # def 1.0/.45/.12
        ("0.30", "0.65", "1.00"),
        ("0.85", "0.30", "1.00"),
        ("0.40", "1.00", "0.55"),
    ],
    "cl_avfx_blackhole_inner_color_": [                     # def 1.0/.95/.78
        ("0.80", "0.90", "1.00"),
        ("1.00", "0.75", "0.85"),
    ],
    "cl_avfx_blackhole_outer_color_": [                     # def 1.0/.26/.04
        ("0.30", "0.55", "1.00"),
        ("0.75", "0.20", "1.00"),
        ("0.20", "0.90", "0.60"),
    ],
    "cl_avfx_earth_color_": [                               # def 1/1/1
        ("0.85", "0.95", "1.10"),   # colder oceans
        ("1.10", "1.00", "0.85"),   # warm sunset cast
        ("0.90", "1.05", "0.90"),   # green-shifted
    ],
    "cl_avfx_dust_color_": [                                # def .70/.70/.68
        ("0.80", "0.70", "0.55"),   # dry tan
        ("0.60", "0.65", "0.75"),   # cold grey-blue
    ],
}

# Signature style axes (Codex corrective C1): the primary style bundle of a
# family.  When the family is active in Full chaos, each signature axis is
# ALWAYS assigned and prefers a non-default bin/tuple, so every generation
# makes a visible style decision.  Entries ending in '_' are palette bases;
# all entries must resolve to a generated domain/palette (FATAL otherwise).
SIGNATURE_AXES = {
    "rain":      ["cl_avfx_rain_drop_shape", "cl_avfx_rain_drop_size"],
    "snow":      ["cl_avfx_snow_flakes_3d_size", "cl_avfx_snow_surface_style"],
    "adm":       ["cl_avfx_dust_color_", "cl_avfx_mist_color_",
                  "cl_avfx_ash_ember_fraction"],
    "sky":       ["cl_avfx_sky_procedural_brightness", "cl_avfx_sky_darkness"],
    "stars":     ["cl_avfx_stars_brightness", "cl_avfx_stars_yaw"],
    "sun":       ["cl_avfx_sun_color_"],
    "moon":      ["cl_avfx_moon_color_", "cl_avfx_moon_rotation_yaw"],
    "planets":   ["cl_avfx_earth_color_", "cl_avfx_planet_jupiter_lon"],
    "meteors":   ["cl_avfx_meteor_size", "cl_avfx_meteor_trail_length",
                  "cl_avfx_meteor_color_",
                  "cl_avfx_meteor_color_variation",
                  "cl_avfx_meteor_impact_color_variation"],
    "comets":    ["cl_avfx_comet_tail_length", "cl_avfx_comet_rate",
                  "cl_avfx_comet_color_",
                  "cl_avfx_comet_color_variation"],
    "ships":     ["cl_avfx_spaceships_color_", "cl_avfx_spaceships_model"],
    "blackhole": ["cl_avfx_blackhole_outer_color_", "cl_avfx_blackhole_jet_color_"],
    "lightning": ["cl_avfx_lightning_branch_decay", "cl_avfx_lightning_sky_flash_coverage"],
    "volfog":    ["cl_avfx_volfog_color_", "cl_avfx_volfog_noise_scale"],
    "volclouds": ["cl_avfx_volclouds_l2_scale", "cl_avfx_volclouds_l1_wind_speed"],
    "grass":     ["cl_avfx_surface_grass_color_", "cl_avfx_surface_grass_height"],
    "mold":      ["cl_avfx_surface_materials_mold_tint_", "cl_avfx_surface_materials_mold_variant"],
    "brick":     ["cl_avfx_surface_materials_brick_tint_", "cl_avfx_surface_materials_brick_variant"],
    "cracks":    ["cl_avfx_surface_materials_cracks_variant", "cl_avfx_surface_materials_cracks_scale"],
    "greenery":  ["cl_avfx_surface_materials_greenery_tint_", "cl_avfx_surface_materials_greenery_variant"],
    "wallwater": ["cl_avfx_surface_materials_wall_water_variant", "cl_avfx_surface_materials_wall_water_wetness"],
    "floorcov":  ["cl_avfx_surface_materials_floor_surfaces_tint_", "cl_avfx_surface_materials_floor_surfaces_material"],
    "wallcov":   ["cl_avfx_surface_materials_wall_surfaces_tint_", "cl_avfx_surface_materials_wall_surfaces_material"],
    "wildlife":  ["cl_avfx_surface_materials_crawlers_tint_", "cl_avfx_surface_materials_crawlers_variant"],
    "surfall":   ["cl_avfx_surface_materials_seed"],
    "water":     ["cl_avfx_water_color", "cl_avfx_water_wave_scale"],
    "puddles":   ["cl_avfx_rain_puddle_surface_style", "cl_avfx_rain_puddle_runoff_style"],
}

# Axes whose ascending bin index carries a real performance cost; the planner
# adds bin_index * weight to the plan cost so tier budgets stay honest.
COST_AXES = {
    "cl_avfx_density": 3, "cl_avfx_particle_multiplier": 3,
    "cl_avfx_rain_puddle_count": 2, "cl_avfx_rain_puddle_density": 2,
    "cl_avfx_surface_grass_density": 3, "cl_avfx_surface_grass_max_instances": 2,
    "cl_avfx_surface_materials_crawlers_density": 2,
    "cl_avfx_volclouds_layers": 4, "cl_avfx_volclouds_density": 2,
    "cl_avfx_volclouds_layer_count": 6,
    "cl_avfx_volfog_density": 2, "cl_avfx_lightning_frequency": 1,
    "cl_avfx_snow_accum_count": 2, "cl_avfx_stars_real_count": 1,
}

# ---------------------------------------------------------------------------
# Explicit preserved-policy table (Codex corrective C3).  Every writer-owned
# name that is not excluded / chassis / master / domain / recipe must match
# EXACTLY one rule below; an unmatched name is a FATAL error, never a silent
# catch-all.  Rules are (kind, pattern, reason): kind 'p' = prefix,
# 'c' = contains, 'e' = exact.
# ---------------------------------------------------------------------------
PRESERVED_RULES = [
    ("e", "cl_avfx_surface_grass_shadow_strength", "final independent object-shadow tier policy"),
    ("p", "cl_avfx_surface_ivy_", "independent object selector owns bounded appearance domains; remaining values use registration defaults"),
    ("p", "cl_avfx_surface_ferns_", "independent object selector owns bounded appearance domains; remaining values use registration defaults"),
    ("p", "cl_avfx_surface_rubble_", "independent object selector owns bounded appearance domains; remaining values use registration defaults"),
    ("p", "cl_avfx_surface_soil_", "independent object selector owns bounded appearance domains; remaining values use registration defaults"),
    ("p", "cl_avfx_surface_leaves_", "independent object selector owns bounded appearance domains; remaining values use registration defaults"),

    ("c", "_surfaces_metal_", "per-layer metal response defaults; manual fine tuning, not mirror/model reflection tier policy"),
    ("p", "cl_avfx_audio",        "audio policy: the generator never touches sound"),
    ("c", "_audio",               "audio policy: the generator never touches sound"),
    ("e", "cl_avfx_spaceships_sound", "audio policy: the generator never touches sound"),
    ("p", "cl_avfx_flashlight_",  "player flashlight tool preference, not scene state"),
    ("p", "cl_avfx_weapon_",      "combat feedback policy (weapon impacts)"),
    ("c", "_interact_",           "gameplay/contact interaction policy"),
    ("c", "_contact_",            "gameplay/contact interaction policy"),
    ("c", "_blood",               "blood policy is never randomized"),
    ("x", "particle-enable",
     "ordinary-AVFX particle family switch: Full chaos rolls the COLOUR of "
     "these families and never their Enable, so a particle stream can never "
     "vanish at random (PO 2026-08-30)"),
    ("e", "cl_avfx_surface_grass_interaction", "gameplay/contact interaction policy"),
    ("e", "cl_avfx_surface_materials_crawlers_grass_interaction",
                                   "gameplay/contact interaction policy"),
    ("e", "cl_avfx_surface_materials_crawlers_puddle_wake",
                                   "interaction-response master stays at its accepted default; wake children vary"),
    ("e", "cl_avfx_surface_materials_crawlers_walls",
                                   "wall-crawl placement kept at accepted default (species readability)"),
    ("p", "cl_avfx_surface_materials_crawlers_wall_",
                                   "wall-crawl placement kept at accepted default (species readability)"),
    ("e", "cl_avfx_snow_gpu_material_min_fill_effective", "engine-computed frame-arbitrated marker"),
    ("e", "cl_avfx_snow_gpu_pom_grow_effective",          "engine-computed frame-arbitrated marker"),
    ("e", "cl_avfx_snow_wall_fill_eff",                   "engine-computed frame-arbitrated marker"),
    ("e", "cl_avfx_sun_manual_hour_control",              "engine-computed frame-arbitrated marker"),
    ("e", "cl_avfx_rain_puddle_surface_objects", "puddle Surface Objects reflection policy: Ultra and Extra only"),
    ("c", "_reflection",          "reflection tier-policy owned (ordinary Ultra+, mirror Extra only)"),
    ("p", "cl_avfx_surface_mirror", "Mirror Surfaces system: Extra-only recipe rows own it"),
    ("p", "cl_avfx_snow_gpu_",    "GPU snow accumulation infrastructure (spill graph/resolutions/WU thresholds); visible snow axes are domains"),
    ("p", "cl_avfx_snow_flashlight_", "flashlight response coupling, tool-linked not scene state"),
    ("p", "cl_avfx_snow_celestial_",  "celestial lighting response tuning; varying washes accepted balance"),
    ("p", "cl_avfx_snow_mesh",    "snow mesh backend infrastructure"),
    ("e", "cl_avfx_snow_dlight_headroom", "dynamic-light headroom safety bound"),
    ("e", "cl_avfx_snow_volume_align_surface", "geometry alignment infrastructure"),
    ("e", "cl_avfx_snow_wall_smear_height_wu", "world-unit geometry bound tied to map scale"),
    ("e", "cl_avfx_world",        "global AVFX enable policy (owned by the enable action)"),
    ("e", "cl_avfx_world_auto",   "global AVFX enable policy (owned by the enable action)"),
    ("e", "cl_avfx_sky",          "sky master owned by the sky identity stage"),
    ("e", "cl_avfx_sky_override_mode", "sky pipeline infrastructure"),
    ("e", "cl_avfx_static_sky_cell",   "sky pipeline infrastructure"),
    ("e", "cl_avfx_rain_gpu",     "weather renderer backend master (policy)"),
    ("e", "cl_avfx_rain_gpu_debris", "backend auto flag (-1 auto), not a visual axis"),
    ("e", "cl_avfx_rain_puddle_cascade_field_density", "no guided menu range; no accepted non-default evidence"),
    ("e", "cl_avfx_stars_twinkle_strength", "no guided menu range; no accepted non-default evidence"),
    ("e", "cl_avfx_stars_procedural",       "no guided menu range; no accepted non-default evidence"),
    ("e", "cl_avfx_stars_bloom_blur_iterations", "post-processing cost knob, not a visual style axis"),
    ("e", "cl_avfx_sun_arc_apex", "no guided menu range; no accepted non-default evidence"),
    ("e", "cl_avfx_sun_arc_yaw",  "no guided menu range; no accepted non-default evidence"),
    ("e", "cl_avfx_moon_smooth",  "quality smoothing tuning, not a style axis"),
    ("e", "cl_avfx_earth_smooth", "quality smoothing tuning, not a style axis"),
    ("e", "cl_avfx_earth_edge_smooth_inset", "quality smoothing tuning, not a style axis"),
    ("e", "cl_avfx_earth_halo_phase_shape",  "phase-coupled halo geometry; follows earth_phase"),
    ("e", "cl_avfx_planets_position_mode",   "layout arbitration policy (no guided range)"),
    ("e", "cl_avfx_blackhole_position_mode", "layout arbitration policy (no guided range)"),
    ("e", "cl_avfx_blackhole_render_scale",  "render-resolution cost knob"),
    ("e", "cl_avfx_blackhole_temporal_stability", "temporal filtering infrastructure"),
    ("e", "cl_avfx_blackhole_cloud_occlusion",    "cross-family occlusion response tuning"),
    ("p", "cl_avfx_blackhole_capture_", "accepted capture-family tuning (family defaults OFF)"),
    ("e", "cl_avfx_blackhole_surface_min_core_degrees", "safety geometry bound"),
    ("e", "cl_avfx_blackhole_surface_overhead_cone",    "safety geometry bound"),
    ("c", "_force_bloom",         "post-processing pipeline forcing flag"),
    ("e", "cl_avfx_lightning_bloom_force_post", "post-processing pipeline forcing flag"),
    ("e", "cl_avfx_lightning_impact_dlight", "dynamic-light budget policy"),
    ("e", "cl_avfx_lightning_monster_arcs",      "combat-adjacent effect policy"),
    ("e", "cl_avfx_lightning_monster_corpse_fx", "combat-adjacent effect policy"),
    ("e", "cl_avfx_meteor_impact_puddle_evap",   "cross-family interaction response"),
    ("e", "cl_avfx_meteor_impact_puddle_evap_radius", "cross-family interaction response"),
    ("e", "cl_avfx_meteor_impact_water_steam",   "cross-family interaction response"),
    ("e", "cl_avfx_meteor_impact_shimmer_radius", "world-unit radius tied to map scale"),
    ("e", "cl_avfx_volfog_flashlight_scatter", "flashlight response coupling, tool-linked not scene state"),
    ("e", "cl_avfx_volclouds_adaptive",        "adaptive performance infrastructure"),
    ("e", "cl_avfx_volclouds_temporal_jitter", "temporal filtering infrastructure"),
    ("e", "cl_avfx_volclouds_trans_cutoff",    "transparency cutoff infrastructure"),
    ("e", "cl_avfx_volclouds_lightning_local_falloff", "cross-family lighting response tuning"),
    ("e", "cl_avfx_sky_blue_cloud_preserve", "covered by curated bins"),  # promoted; rule kept inert
    ("e", "cl_avfx_surface_grass_lighting", "lighting master stays on; response strengths vary as domains"),
    ("e", "cl_avfx_surface_grass_wind",     "wind master stays on; wind strength/speed vary as domains"),
    ("e", "cl_avfx_surface_materials_floor_surfaces_floors", "primary placement lane stays on; secondary lanes vary"),
    ("e", "cl_avfx_surface_materials_wall_surfaces_walls",   "primary placement lane stays on; secondary lanes vary"),
    ("e", "cl_avfx_constellation", "master owned by the stars family (accepted default)"),
    ("e", "cl_avfx_ash_dlights",   "dynamic-light budget policy"),
    ("e", "cl_avfx_spaceships_horizon_clip", "safety geometry bound"),
    ("e", "cl_avfx_surface_grass_light_celestial", "lighting response master; strength varies as a domain"),
    ("e", "cl_avfx_surface_grass_light_dynamic",   "lighting response master; strength varies as a domain"),
    ("e", "cl_avfx_surface_grass_light_emissive",  "lighting response master; strength varies as a domain"),
    ("e", "cl_avfx_surface_grass_light_lightning", "lighting response master; strength varies as a domain"),
    ("e", "cl_avfx_surface_grass_light_flashlight", "flashlight response coupling, tool-linked not scene state"),
    ("e", "cl_avfx_surface_grass_light_flashlight_strength", "flashlight response coupling, tool-linked not scene state"),
    ("e", "cl_avfx_surface_grass_light_celestial_night_tint", "packed response color string tuned per accepted presets"),
    ("e", "cl_avfx_surface_grass_light_dynamic_color",  "packed response color string tuned per accepted presets"),
    ("e", "cl_avfx_surface_grass_light_emissive_color", "packed response color string tuned per accepted presets"),
]


def particle_family_enable(name):
    """Exactly the ordinary-AVFX particle family Enable switches."""
    return (name.startswith("cl_avfx_particle_")
            and name.endswith("_enable")
            and not name.startswith("cl_avfx_particle_rgb_"))


def preserved_reason(name):
    for kind, pat, reason in PRESERVED_RULES:
        if kind == "x":
            if pat == "particle-enable" and particle_family_enable(name):
                return reason
            continue
        if kind == "e" and name == pat:
            return reason
        if kind == "p" and name.startswith(pat):
            return reason
        if kind == "c" and pat in name:
            return reason
    return None

# Correlation caps (TZ §5 "Colors and correlations"): when the driver axis
# lands in its TOP HALF of bins, the driven axis is capped to its bottom
# half.  Encoded as name pairs; the planner resolves indices at run time.
CORRELATIONS = [
    ("cl_avfx_rain_puddle_max_size",  "cl_avfx_rain_puddle_count"),
    ("cl_avfx_surface_grass_height",  "cl_avfx_surface_grass_density"),
    ("cl_avfx_volclouds_layers",      "cl_avfx_volclouds_density"),
    ("cl_avfx_lightning_branch_density", "cl_avfx_lightning_frequency"),
    ("cl_avfx_moon_size",             "cl_avfx_sun_size"),
]


def load_defaults():
    d = {}
    for line in io.open(SCHEMA, encoding="utf-8"):
        if line.startswith("#") or not line.strip():
            continue
        name, _, val = line.rstrip("\n").partition("\t")
        d[name] = val
    return d


def load_preset(fn):
    vals = {}
    order = []
    for line in io.open(os.path.join(VP, fn), encoding="latin-1"):
        m = SET_RE.match(line.strip())
        if m:
            if m.group(1) not in vals:
                order.append(m.group(1))
            vals[m.group(1)] = m.group(2)
    return vals, order


def norm(v):
    try:
        f = float(v)
        s = ("%.6f" % f).rstrip("0").rstrip(".")
        return s if s else "0"
    except ValueError:
        return v


def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def separate_metal_observations(name, seen, metal_by_selector):
    """Metal has ONE category roll, never a second chance in scalar bins.

    A new factory snapshot may carry any metal recipe. Mining it into the
    legacy scalar pool would turn 20% into 20% + 80% * scalar-metal-share.
    Other authored axes and their order are deliberately unchanged.
    """
    metal = metal_by_selector.get(name)
    if metal is None:
        return seen
    legacy = {key: value for key, value in seen.items() if key not in metal}
    if not legacy:
        raise ValueError("no nonmetal fallback for " + name)
    return legacy


def main():
    defaults = load_defaults()
    kv_pool = []          # list of (name, value)
    rows = []             # (kind, id, identity, tier, tier_min, cost, first, count, source)
    digest = hashlib.sha256()
    digest.update(io.open(SCHEMA, "rb").read())
    # Discrete accepted recipe IDs are not scalar chaos knobs: never run them
    # through the ten-bin thinning or tier-index caps. Keep the complete metal
    # category as a shared extension for Full AND Reasonable. Old scalar bins
    # and their RNG draw order remain byte-stable.
    with io.open(COVERING_CATALOG, "rb") as f:
        covering_bytes = f.read()
    digest.update(covering_bytes)
    covering_catalog = json.loads(covering_bytes)
    metal_ids, covering_totals = {}, {}
    for side in ("floor", "wall"):
        recipes = covering_catalog["catalogs"][side]
        ids = [r["id"] for r in recipes]
        if ids != list(range(1, len(recipes) + 1)):
            raise SystemExit("FATAL: non-contiguous covering catalog: " + side)
        metal_ids[side] = [r["id"] for r in recipes if r["category"] == "metal"]
        if not metal_ids[side]:
            raise SystemExit("FATAL: missing metal category: " + side)
        covering_totals[side] = len(recipes)

    metal_by_selector = {
        f"cl_avfx_surface_materials_{side}_surfaces_material":
        {str(ident) for ident in metal_ids[side]} for side in ("floor", "wall")
    }

    def add_kvs(pairs):
        first = len(kv_pool)
        kv_pool.extend(pairs)
        return first, len(pairs)

    def delta_of(fn, scope=None, want_reflection=False, chassis_only=False):
        vals, order = load_preset(fn)
        digest.update(io.open(os.path.join(VP, fn), "rb").read())
        pairs = []
        for name in sorted(vals):
            if name not in defaults:
                continue                       # gl_dynamic/cl_lights/music wrapper
            if excluded(name):
                continue
            if chassis_only:
                if name not in CHASSIS_KEYS:
                    continue
            elif scope is not None:
                if name in GLOBAL_KEYS:
                    continue
                if not any(name == p or name.startswith(p) for p in scope):
                    continue
                if is_reflection(name) != want_reflection:
                    continue
            if norm(defaults[name]) == norm(vals[name]):
                continue                       # equal to registration default
            pairs.append((name, vals[name]))
        return pairs

    # weather recipes: full deltas (reflection rows allowed only in tier-5
    # sources, where they are part of the accepted Extra presets)
    for identity, tiers in sorted(TIER_FILES.items()):
        for tier, fn in sorted(tiers.items()):
            vals, _ = load_preset(fn)
            pairs = []
            digest.update(io.open(os.path.join(VP, fn), "rb").read())
            for name in sorted(vals):
                if name not in defaults or excluded(name):
                    continue
                if norm(defaults[name]) == norm(vals[name]):
                    continue
                if tier < 4 and is_reflection(name):
                    # tier presets below Ultra keep reflections at default 0.
                    raise SystemExit(
                        f"FATAL: {fn} carries non-default reflection row "
                        f"{name} below Ultra")
                if tier < 5 and is_mirror(name):
                    raise SystemExit(
                        f"FATAL: {fn} carries a Mirror Surfaces row "
                        f"{name} below Extra")
                pairs.append((name, vals[name]))
            first, count = add_kvs(pairs)
            rows.append(("recipe", f"{identity}_t{tier}", identity, tier,
                         tier, 0, first, count, fn))

    # ash/dust/mist chassis rows reuse the rain tier chassis knobs
    for tier, fn in sorted(TIER_FILES["rain"].items()):
        pairs = delta_of(fn, chassis_only=True)
        first, count = add_kvs(pairs)
        rows.append(("chassis", f"adm_t{tier}", "adm", tier, tier, 0,
                     first, count, fn))

    # theme slices
    for row_id, scope, fn, tier_min, cost in SLICES:
        want_refl = scope in (REFLECTION_PREFIXES, ORDINARY_REFLECTION_PREFIXES,
                              MIRROR_PREFIXES)
        pairs = delta_of(fn, scope=scope, want_reflection=want_refl)
        if not pairs:
            raise SystemExit(f"FATAL: slice {row_id} from {fn} is empty")
        first, count = add_kvs(pairs)
        rows.append(("slice", row_id, "-", -1, tier_min, cost,
                     first, count, fn))

    # ---------------- Full Chaos: typed domains, palettes, coverage --------
    all_presets = {}
    for fn in sorted(os.listdir(VP)):
        if fn.endswith(".cfg"):
            vals, _ = load_preset(fn)
            all_presets[fn] = vals

    def observed_values(name):
        seen = {}
        dflt = defaults.get(name)
        if dflt is not None:
            seen[norm(dflt)] = dflt
        for vals in all_presets.values():
            v = vals.get(name)
            if v is not None:
                seen.setdefault(norm(v), v)
        return separate_metal_observations(name, seen, metal_by_selector)

    def sort_bins(vals):
        try:
            return sorted(vals, key=lambda s: float(s))
        except ValueError:
            return sorted(vals)

    recipe_names = {name for name, _v in kv_pool}
    kv_names_only = set(recipe_names)

    FAMILY_ORDER = ["particles",
                    "rain", "snow", "adm", "sky", "stars", "sun", "moon",
                    "planets", "meteors", "comets", "ships", "blackhole",
                    "lightning", "volfog", "volclouds", "grass",
                    "mold", "brick", "cracks", "greenery", "wallwater",
                    "floorcov", "wallcov", "surfall", "wildlife",
                    "water", "puddles"]

    REQUIRED_FAMILY_MIN = {
        "rain": 5, "snow": 8, "adm": 5, "sky": 6, "stars": 10, "sun": 6,
        "moon": 6, "planets": 8, "meteors": 4, "comets": 4, "ships": 5,
        "blackhole": 12, "lightning": 12, "volfog": 8, "volclouds": 12,
        "grass": 8, "mold": 5, "brick": 8, "cracks": 10, "greenery": 8,
        "wallwater": 6, "floorcov": 15, "wallcov": 15, "surfall": 2,
        "wildlife": 6, "water": 10, "puddles": 6,
    }

    schema_names = list(defaults.keys())
    assigned = {}
    domains = []          # (family, name, bins[list of value strings])
    palettes = []         # (family, base, tuples[list of (r,g,b) strings])

    # palette grouping first: correlated RGB triples, never independent rolls
    palette_bases = {}
    for name in schema_names:
        suffixes = ("_color_r", "_tint_r")
        if name.startswith(PARTICLE_COLOUR_PREFIX):
            # Q2PRO-X 1.6 SPRGB-1: this one explicitly owned prefix names its
            # channels bare.  Accepted for it and for nothing else, so no
            # unrelated pair of cvars can accidentally become a palette.
            suffixes = ("_r",)
        for suffix in suffixes:
            if name.endswith(suffix):
                base = name[:-1]           # strip 'r', keep the underscore
                g_name, b_name = base + "g", base + "b"
                if g_name in defaults and b_name in defaults:
                    palette_bases[base] = (name, g_name, b_name)
                break

    def family_of(name):
        for fam in FAMILY_ORDER:
            for p in FAMILY_PREFIXES[fam]:
                if name == p or name.startswith(p):
                    return fam
        return None

    sig_names = set()
    for _fam, axes in SIGNATURE_AXES.items():
        for a in axes:
            sig_names.add(a)

    # PO 2026-08-23: "в хаосе должен быть ХАОС цвета" — in Full chaos every RGB
    # triple is rolled per channel across the control's WHOLE guided range, not
    # picked as a curated tuple.  The ladder below is that range, read from the
    # guided menu itself (the same rows the user drags), quantized to 21 steps
    # so the extremes and the middle are all reachable.  Reasonable keeps the
    # curated tuples: the accepted frozen path is not touched by this.
    menu_ranges = read_menu_ranges()
    global _MENU_RANGES
    _MENU_RANGES = menu_ranges

    def chaos_ladder(rn, gn, bn, fixed_precision=None):
        rr = menu_ranges.get(rn)
        if rr is None or menu_ranges.get(gn) != rr or menu_ranges.get(bn) != rr:
            raise SystemExit(
                "palette %s: the three channels must share one guided menu "
                "range (got %r / %r / %r) — the Full-chaos colour ladder is "
                "derived from it" % (rn, rr, menu_ranges.get(gn),
                                     menu_ranges.get(bn)))
        lo, hi = rr
        steps = 20
        out = []
        for i in range(steps + 1):
            v = lo + (hi - lo) * i / steps
            if fixed_precision is None:
                s = ("%.2f" % v).rstrip("0").rstrip(".")
            else:
                s = ("%.*f" % (fixed_precision, v))
            out.append(s if s else "0")
        seen, uniq = set(), []
        for v in out:
            if v not in seen:
                seen.add(v)
                uniq.append(v)
        return uniq

    for base, (rn, gn, bn) in sorted(palette_bases.items()):
        fam = family_of(rn)
        if fam is None or excluded(rn) or domain_filtered(rn):
            continue
        forced_custom = (fam == "particles"
                         or FORCED_CUSTOM_PALETTES.get(base) == fam)
        tuples = {}
        for vals in all_presets.values():
            if rn in vals and gn in vals and bn in vals:
                key = (norm(vals[rn]), norm(vals[gn]), norm(vals[bn]))
                tuples.setdefault(key, (vals[rn], vals[gn], vals[bn]))
        dr, dg, db = defaults.get(rn), defaults.get(gn), defaults.get(bn)
        if dr is not None and dg is not None and db is not None:
            tuples.setdefault((norm(dr), norm(dg), norm(db)), (dr, dg, db))
        for t in CURATED_PALETTE_TUPLES.get(base, []):
            tuples.setdefault((norm(t[0]), norm(t[1]), norm(t[2])), t)
        # A palette normally needs two materially used tuples (the anti-fake
        # rule).  Forced-Custom colours are the documented exception: their
        # Full-chaos variation comes from the guided menu ladder the PO asked
        # for, not from values shipped presets happen to use, so a single
        # registration-default tuple is enough to enrol them.
        if len(tuples) >= 2 or forced_custom:
            ordered = sorted(tuples.values())
            def_tuple = -1
            if dr is not None and dg is not None and db is not None:
                dkey = (norm(dr), norm(dg), norm(db))
                for ti, tv in enumerate(ordered):
                    if (norm(tv[0]), norm(tv[1]), norm(tv[2])) == dkey:
                        def_tuple = ti
                        break
            # A rolled colour in this exact policy set is inert unless its own
            # Custom toggle is on, so the palette carries it and the planner
            # forces it to 1 in the same assignment.
            custom = None
            if forced_custom and base.endswith("_"):
                custom = base[:-1] + "_custom"
            # A particle colour palette is a SIGNATURE axis: Full chaos must
            # assign every one on every plan (the PO asked for
            # colour chaos everywhere), and a signature palette also refuses to
            # land exactly on its registration default, so no family can come
            # back looking untouched.
            sig = 1 if (base in sig_names or forced_custom) else 0
            # The meteor defaults are registered with six decimal places.
            # Preserve that spelling in its chaos ladder so the core's
            # signature retry recognises the exact numeric default triplet and
            # cannot return it as a supposedly non-default roll.
            ladder_precision = 6 if base in FORCED_CUSTOM_PALETTES else None
            palettes.append((fam, base, ordered, sig, def_tuple,
                             chaos_ladder(rn, gn, bn, ladder_precision), custom))
            for n in (rn, gn, bn):
                assigned[n] = ("domain", fam)
            if custom:
                assigned[custom] = ("domain", fam + " (forced on with the "
                                               "rolled colour)")

    for name in schema_names:
        if name in assigned:
            continue
        if excluded(name) or domain_filtered(name):
            continue
        if name in MASTER_NAMES:
            continue                       # planner-owned master, never a domain
        fam = family_of(name)
        if fam is None or name in GLOBAL_KEYS:
            continue
        forced_value = FORCED_FULL_CHAOS_DOMAIN_VALUES.get(name)
        if forced_value is not None:
            expected_fam, value = forced_value
            dflt = defaults.get(name)
            if fam != expected_fam or dflt is None or norm(value) == norm(dflt):
                raise SystemExit(
                    f"FATAL: forced Full-chaos domain {name} has invalid "
                    f"family/default policy ({fam!r}, {dflt!r})")
            rng = menu_ranges.get(name)
            if (rng is None or float(value) < rng[0]
                    or float(value) > rng[1]):
                raise SystemExit(
                    f"FATAL: forced Full-chaos value {name}={value} is not "
                    "inside its guided menu range")
            # Index zero survives every tier cap, guaranteeing the maximum
            # per-event colour spread rather than a merely non-zero accident.
            bins = [value, dflt]
        else:
            seen = observed_values(name)
            bins = list(seen.values())
            if name in CURATED_EXTRA_BINS:
                have = {norm(v) for v in bins}
                for v in CURATED_EXTRA_BINS[name]:
                    if norm(v) not in have:
                        bins.append(v)
            if len(bins) < 2:
                continue                   # degenerate: not a chaos axis
            bins = fill_thin_axis(name, bins)
            bins = sort_bins(bins)
            if len(bins) > 10:             # even subsample, keep endpoints
                step = (len(bins) - 1) / 9.0
                bins = [bins[round(i * step)] for i in range(10)]
        def_bin = -1
        dflt = defaults.get(name)
        if dflt is not None:
            for bi, bv in enumerate(bins):
                if norm(bv) == norm(dflt):
                    def_bin = bi
                    break
        domains.append((fam, name, bins,
                        1 if name in sig_names or forced_value else 0,
                        def_bin))
        assigned[name] = ("domain", fam)

    # every signature entry must resolve to a generated domain or palette
    dom_names = {n for _f, n, _b, _s, _d in domains}
    pal_bases = {b for _f, b, _t, _s, _d, _l, _c in palettes}
    for fam, axes in sorted(SIGNATURE_AXES.items()):
        for a in axes:
            if a.endswith("_") and a in pal_bases:
                continue
            if a in dom_names:
                continue
            raise SystemExit(f"FATAL: signature axis {a} of family {fam} "
                             f"resolves to no generated domain/palette")

    fam_counts = {}
    for fam, _n, _b, _s, _d in domains:
        fam_counts[fam] = fam_counts.get(fam, 0) + 1
    for fam, base, _t, _s, _d, _l, _c in palettes:
        fam_counts[fam] = fam_counts.get(fam, 0) + 1
    for fam, need in sorted(REQUIRED_FAMILY_MIN.items()):
        have = fam_counts.get(fam, 0)
        if have < need:
            raise SystemExit(f"FATAL: family {fam} has only {have} chaos axes "
                             f"(requires >= {need}) — widen capture or curate")

    # primary surface palettes must stay materially diverse (Codex C4.1)
    PRIMARY_PALETTE_MIN = {
        "cl_avfx_surface_grass_color_": 6,
        "cl_avfx_surface_materials_mold_tint_": 6,
        "cl_avfx_surface_materials_wall_surfaces_tint_": 6,
        "cl_avfx_surface_materials_floor_surfaces_tint_": 6,
    }
    pal_by_base = {b: t for _f, b, t, _s, _d, _l, _c in palettes}
    for base, need in sorted(PRIMARY_PALETTE_MIN.items()):
        have = len(pal_by_base.get(base, ()))
        if have < need:
            raise SystemExit(f"FATAL: primary palette {base} has {have} "
                             f"tuples (requires >= {need})")

    # coverage manifest: every writer-owned name classified exactly once;
    # a preserved name without an explicit reason is FATAL (no catch-all).
    coverage_rows = []
    unmatched = []
    for name in schema_names:
        if excluded(name):
            cls, ev = "excluded", "generator exclusion (TZ §6)"
        elif name in GLOBAL_KEYS:
            cls, ev = "chassis", "tier/identity chassis key"
        elif name in MASTER_NAMES:
            cls, ev = "master", "planner-owned master (stages 5/7/9/11)"
        elif name in assigned:
            cls, ev = "domain", assigned[name][1]
        elif name in kv_names_only:
            cls, ev = "recipe", "accepted recipe/slice value"
        else:
            reason = preserved_reason(name)
            if reason is None:
                unmatched.append(name)
                reason = "<UNMATCHED>"
            cls, ev = "preserved", reason
        coverage_rows.append((name, cls, ev))
    if unmatched:
        for name in unmatched:
            sys.stderr.write(f"UNMATCHED preserved name: {name}\n")
        raise SystemExit(f"FATAL: {len(unmatched)} preserved names have no "
                         f"explicit policy rule (PRESERVED_RULES)")
    cov_path = os.path.join(ROOT, "tools", "data",
                            "avfx_generator_coverage_manifest.tsv")
    with io.open(cov_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("# GENERATED by tools/gen_avfx_preset_generator_data.py\n")
        f.write("name\tclass\tevidence\n")
        for name, cls, ev in coverage_rows:
            f.write(f"{name}\t{cls}\t{ev}\n")

    manifest = digest.hexdigest()

    with io.open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("/* GENERATED by tools/gen_avfx_preset_generator_data.py — DO NOT EDIT.\n")
        f.write(" * Appearance values come from reviewed shipped presets; metal IDs\n")
        f.write(" * come from the covering manifest. Deltas use the captured runtime schema\n")
        f.write(" * registration defaults.  The contract guard regenerates and\n")
        f.write(" * byte-compares this file, so a stale catalog fails RED.\n")
        f.write(f" * input-manifest-sha256: {manifest}\n */\n\n")
        f.write(f"#define APG_DATA_MANIFEST \"{manifest}\"\n\n")
        for side in ("floor", "wall"):
            f.write(f"static const char *const apg_{side}_metal_ids[] = {{\n")
            for ident in metal_ids[side]:
                f.write(f'    "{ident}",\n')
            f.write("};\n\n")
        f.write("static const apg_material_extension_t apg_material_extensions[] = {\n")
        for side in ("floor", "wall"):
            master = f"cl_avfx_surface_materials_{side}_surfaces"
            f.write(f'    {{ "{master}", "{master}_material", apg_{side}_metal_ids, '
                    f'{len(metal_ids[side])}, {covering_totals[side]} }},\n')
        f.write("};\n\n")
        f.write("static const apg_kv_t apg_kv_pool[] = {\n")
        for name, value in kv_pool:
            f.write(f"    {{ {cstr(name)}, {cstr(value)} }},\n")
        f.write("};\n\n")
        f.write("static const apg_row_t apg_rows[] = {\n")
        for kind, row_id, identity, tier, tier_min, cost, first, count, src in rows:
            kindc = {"recipe": "APG_ROW_RECIPE", "chassis": "APG_ROW_CHASSIS",
                     "slice": "APG_ROW_SLICE"}[kind]
            f.write(f"    {{ {kindc}, {cstr(row_id)}, {cstr(identity)}, "
                    f"{tier}, {tier_min}, {cost}, {first}, {count}, {cstr(src)} }},\n")
        f.write("};\n\n")

        # Full-chaos bins/domains/palettes/correlations
        bin_pool = []
        dom_meta = []
        for fam, name, bins, sig, def_bin in domains:
            dom_meta.append((fam, name, len(bin_pool), len(bins),
                             COST_AXES.get(name, 0), sig, def_bin))
            bin_pool.extend(bins)
        pal_meta = []
        for fam, base, tuples, sig, def_tuple, ladder, custom in palettes:
            first = len(bin_pool)
            for r, g, b in tuples:
                bin_pool.extend((r, g, b))
            # Full-chaos per-channel ladder (PO 2026-08-23): the whole guided
            # range of the control, so a channel can land anywhere on it.
            chaos_first = len(bin_pool)
            bin_pool.extend(ladder)
            pal_meta.append((fam, base + "r", base + "g", base + "b",
                             first, len(tuples), sig, def_tuple,
                             chaos_first, len(ladder), custom))
        f.write("static const char *const apg_bin_pool[] = {\n")
        for v in bin_pool:
            f.write(f"    {cstr(v)},\n")
        f.write("};\n\n")
        f.write("static const apg_domain_t apg_domains[] = {\n")
        for fam, name, first, count, w, sig, def_bin in dom_meta:
            f.write(f"    {{ {cstr(fam)}, {cstr(name)}, {first}, {count}, {w}, "
                    f"{sig}, {def_bin} }},\n")
        f.write("};\n\n")
        f.write("static const apg_palette_t apg_palettes[] = {\n")
        for (fam, rn, gn, bn, first, count, sig, def_tuple,
             chaos_first, chaos_count, custom) in pal_meta:
            f.write(f"    {{ {cstr(fam)}, {cstr(rn)}, {cstr(gn)}, {cstr(bn)}, "
                    f"{first}, {count}, {sig}, {def_tuple}, "
                    f"{chaos_first}, {chaos_count}, "
                    f"{cstr(custom) if custom else 'NULL'} }},\n")
        f.write("};\n\n")
        f.write("static const apg_corr_t apg_correlations[] = {\n")
        for driver, driven in CORRELATIONS:
            f.write(f"    {{ {cstr(driver)}, {cstr(driven)} }},\n")
        f.write("};\n")
    print(f"wrote {OUT}: {len(kv_pool)} kv entries, {len(rows)} rows, "
          f"manifest {manifest[:16]}…")
    return 0


if __name__ == "__main__":
    sys.exit(main())
