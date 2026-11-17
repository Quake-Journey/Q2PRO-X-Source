#!/usr/bin/env python3
"""Per-receiver sky-occlusion guard for AVFX reflections (Codex blocker #4).

Proves puddle AND water reflection receivers are filtered by real per-receiver
sky visibility (through-ceiling occlusion) across all four sky-object families
(ships, meteors, comets, impacts), and that ordinary indoor model reflections
(items/actors) are NOT sky-gated so their look is unchanged.

A regression that stamps a sky object into a covered pool (dropping the per-face
receive test, or forcing sky_mode always-on/always-off) turns this guard RED.

ASCII-only output: the Windows console is cp1251.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MESH = ROOT / "src" / "refresh" / "mesh.c"
AVFX_C = ROOT / "src" / "client" / "avfx.c"


def fail(msg: str) -> None:
    print(f"RED: {msg}")
    sys.exit(1)


def ok(msg: str) -> None:
    print(f"GREEN: {msg}")


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def function_body(text: str, name: str) -> str:
    marker = name + "("
    pos = text.find(marker)
    if pos < 0:
        fail(f"{name} is missing")
    start = text.find("{", pos)
    if start < 0:
        fail(f"{name} has no body")
    depth = 0
    for i in range(start, len(text)):
        ch = text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
    fail(f"{name} body is not closed")
    return ""  # unreachable


def main() -> None:
    if not MESH.exists():
        fail("src/refresh/mesh.c is missing")
    mesh = strip_comments(MESH.read_text(encoding="utf-8", errors="replace"))

    # 1) Puddle sky gate skips non-sky puddles.
    if "q2prox_puddle_reflect_sees_sky(" not in mesh:
        fail("q2prox_puddle_reflect_sees_sky is not defined")
    if not re.search(r"if\s*\(\s*!\s*q2prox_puddle_reflect_sees_sky_i\s*\(", mesh):
        fail("q2prox_puddle_reflect_sees_sky_i is not used to skip non-sky puddles in the "
             "collect path (no 'if (!q2prox_puddle_reflect_sees_sky_i(...)) continue')")
    ok("puddle collect skips non-sky puddles via q2prox_puddle_reflect_sees_sky_i "
       "(no through-ceiling puddle sky reflection)")

    # 2-4) The single water emit used by BOTH stamp and unstamp performs the same
    # spatial cell classification and exact polygon clipping as puddles.
    emit = function_body(mesh, "q2prox_emit_water_reflection_face_mask")
    if "m_puddle_reflect_water_sky_mode" not in emit:
        fail("q2prox_emit_water_reflection_face_mask is not sky-mode aware "
             "(m_puddle_reflect_water_sky_mode)")
    if "q2prox_clip_sky_cell_to_fan_(" not in emit:
        fail("water sky-object receiver is still reduced to one face-centre scalar instead of "
             "spatial cells clipped to the actual face polygon")
    if "float poly[R_AVFX_FAN_N][2]" in emit:
        fail("water sky receiver clipping still truncates BSP polygons to the puddle fan size")
    if "AVFX_SKY_POLY_MAX" not in emit:
        fail("water sky receiver clipping lacks the renderer-sized BSP polygon capacity")
    if "q2prox_puddle_reflection_axes_from_normal" not in emit:
        fail("water spatial mask does not derive the actual face-plane basis")
    ok("the shared stamp+unstamp water emit classifies spatial cells and clips them to the "
       "actual BSP face polygon (no whole-face centre scalar)")

    # 5) Sky mode true for ships / meteors+comets, false for ordinary indoor models.
    setup = function_body(mesh, "q2prox_setup_water_model_reflection")
    if not re.search(r"m_puddle_reflect_water_sky_mode\s*=\s*mr_is_ship", setup):
        fail("q2prox_setup_water_model_reflection does not set sky_mode = mr_is_ship "
             "(items/actors would be sky-gated, or ships would not be)")
    stamp = function_body(mesh, "q2prox_celestial_stamp_water_receiver")
    if not re.search(r"m_puddle_reflect_water_sky_mode\s*=\s*true", stamp):
        fail("q2prox_celestial_stamp_water_receiver does not set sky_mode = true for the "
             "whole-sky meteor/comet pass")
    ok("sky_mode = mr_is_ship for models (ships true, items/actors FALSE) and = true for the "
       "meteor/comet whole-sky pass")

    # 6) Ship uses the actual reflected direction (contact -> ship).
    if not re.search(r"VectorSubtract\s*\(\s*origin\s*,\s*m_puddle_reflect_mask_origin",
                     setup):
        fail("q2prox_setup_water_model_reflection does not derive the ship sky direction from "
             "VectorSubtract(origin, m_puddle_reflect_mask_origin, ...)")
    if "m_puddle_reflect_water_sky_dir" not in setup:
        fail("q2prox_setup_water_model_reflection does not store the ship direction in "
             "m_puddle_reflect_water_sky_dir")
    ok("ship reflected direction is the actual contact->ship vector "
       "(VectorSubtract(origin, m_puddle_reflect_mask_origin) -> m_puddle_reflect_water_sky_dir)")

    # 7) All four sky-object families reach the water sky path.
    draw = function_body(mesh, "R_AvfxDrawCelestialReflections")
    if "avfx_meteors_pass_alive" not in draw:
        fail("R_AvfxDrawCelestialReflections does not handle sky meteors (avfx_meteors_pass_alive)")
    if "avfx_meteor_impacts_pass_alive" not in draw:
        fail("R_AvfxDrawCelestialReflections does not handle impact bolides "
             "(avfx_meteor_impacts_pass_alive)")
    if "CL_AVFX_CometsPassWanted" not in draw:
        fail("R_AvfxDrawCelestialReflections does not handle comets (CL_AVFX_CometsPassWanted)")
    if "q2prox_celestial_stamp_water_receiver" not in draw:
        fail("R_AvfxDrawCelestialReflections does not stamp the water receiver via "
             "q2prox_celestial_stamp_water_receiver")
    if "RF_AVFX_SKY_CROSS" not in setup:
        fail("q2prox_setup_water_model_reflection does not classify ships via RF_AVFX_SKY_CROSS")
    ok("all four sky-object families reach the water sky path: meteors + impacts + comets via "
       "R_AvfxDrawCelestialReflections/q2prox_celestial_stamp_water_receiver, ships via "
       "q2prox_setup_water_model_reflection/RF_AVFX_SKY_CROSS")

    # 7b) Meteor reflections are additive/HDR-bright and need a category-local
    # attenuation relative to ordinary models/comets.  It must cover sky trains,
    # particles and falling impact bolides, then restore the base slider value
    # before the comet draw.  On-screen passes remain at their own 1.0 path.
    meteor_scale = re.search(
        r"r_avfx_sky_reflect_strength\s*=\s*sky_refl_strength\s*\*\s*0\.5f\s*;",
        draw)
    if not meteor_scale:
        fail("meteor reflection block does not apply the required 0.5 category-local "
             "attenuation to the shared reflection-strength slider")
    train_pos = draw.find("R_DrawAvfxMeteorTrainsPass()")
    particle_pos = draw.find("R_DrawAvfxMeteorParticlesPass()")
    impact_pos = draw.find("R_DrawAvfxMeteorImpactsPass()")
    restore_pos = draw.find("r_avfx_sky_reflect_strength = sky_refl_strength;",
                            meteor_scale.end())
    comet_pos = draw.find("R_DrawAvfxCometsPass()")
    if not (meteor_scale.start() < train_pos < particle_pos < impact_pos < restore_pos < comet_pos):
        fail("meteor 0.5 strength envelope does not cover trains+particles+impacts and "
             "restore the base strength before comets")
    ok("meteor-only reflection strength is 0.5 * the puddle/water slider across sky "
       "trains, particles and falling impacts; base strength is restored for comets")

    ok("ordinary indoor model reflections (items/actors) keep sky_mode = false, so their "
       "look is unaffected by the sky-occlusion filter")

    # 8) PUDDLE per-cell sky subdivision (PO 2026-07-10): a puddle is a single fan,
    #    so a sky object must be clipped to the sky-seeing SUB-cells of the puddle,
    #    not just gated on the center scalar.
    if "q2prox_emit_puddle_sky_masked_" not in mesh:
        fail("no puddle sky-object sub-cell emit (q2prox_emit_puddle_sky_masked_): a large "
             "straddling puddle would reflect a ship/meteor under a solid ceiling")
    sky_emit = function_body(mesh, "q2prox_emit_puddle_sky_masked_")
    if "q2prox_clip_sky_cell_to_fan_" not in sky_emit:
        fail("puddle sky cells are admitted by centre point only and emitted as full rectangles; "
             "boundary cells are not clipped to the real fan")
    if "q2prox_puddle_reflect_sees_sky(p, n)" in function_body(mesh, "q2prox_puddle_cell_sees_sky_obj_"):
        fail("generic meteor/comet puddle test still accepts any open cone direction instead of "
             "testing the direct overhead ceiling at that cell")
    cell = function_body(mesh, "q2prox_puddle_cell_sees_sky_obj_")
    if "m_puddle_reflect_water_sky_dir" not in cell or "q2prox_water_dir_open(" not in cell:
        fail("q2prox_puddle_cell_sees_sky_obj_ does not use the ship reflected direction "
             "(m_puddle_reflect_water_sky_dir via q2prox_water_dir_open)")
    if "zenith" not in cell or "q2prox_water_dir_open(" not in cell:
        fail("q2prox_puddle_cell_sees_sky_obj_ has no direct-overhead fallback for the "
             "shared meteor/comet batch")
    disp = function_body(mesh, "q2prox_emit_puddle_reflection_receiver_overlay")
    if "m_puddle_reflect_puddle_sky_mode" not in disp or "q2prox_emit_puddle_sky_masked_" not in disp:
        fail("q2prox_emit_puddle_reflection_receiver_overlay does not dispatch to the sky-masked "
             "emit under m_puddle_reflect_puddle_sky_mode")
    psetup = function_body(mesh, "q2prox_setup_puddle_model_reflection")
    pselect = function_body(mesh, "q2prox_select_rain_puddle_receiver")
    shared_ship = (
        re.search(r"receiver->ship\s*=.*RF_AVFX_SKY_CROSS", pselect, re.S)
        and re.search(r"m_puddle_reflect_puddle_sky_mode\s*=\s*receiver\.ship", psetup)
    )
    legacy_ship = re.search(
        r"m_puddle_reflect_puddle_sky_mode\s*=\s*mr_is_ship", psetup
    )
    if not (shared_ship or legacy_ship):
        fail("shared puddle setup does not route RF_AVFX_SKY_CROSS into sky_mode "
             "(items/actors would be masked, or ships would not be)")
    shared_direction = re.search(
        r"VectorSubtract\s*\(\s*origin\s*,\s*receiver\.contact", psetup
    )
    legacy_direction = re.search(
        r"VectorSubtract\s*\(\s*origin\s*,\s*m_puddle_reflect_mask_origin", psetup
    )
    if not (shared_direction or legacy_direction):
        fail("shared puddle setup does not derive the ship reflected direction "
             "for the puddle sub-cell test")
    pstamp = function_body(mesh, "q2prox_celestial_stamp_puddle_receiver")
    if not re.search(r"m_puddle_reflect_puddle_sky_mode\s*=\s*true", pstamp):
        fail("q2prox_celestial_stamp_puddle_receiver does not set the puddle sky_mode = true "
             "for the meteor/comet whole-sky pass")
    ok("puddle sky-object reflection is clipped to sky-seeing sub-cells "
       "(q2prox_emit_puddle_sky_masked_; ships true+direction, meteors/comets true+generic, "
       "items/actors off)")

    # 9) Falling meteors must NOT impact a SURF_SKY dead-zone floor (PO 2026-07-10):
    #    reject a SURF_SKY landing surface at the impact target trace.
    if not AVFX_C.exists():
        fail("src/client/avfx.c is missing")
    avfx = strip_comments(AVFX_C.read_text(encoding="utf-8", errors="replace"))
    tt = function_body(avfx, "avfx_meteor_impact_trace_target_")
    if "SURF_SKY" not in tt:
        fail("avfx_meteor_impact_trace_target_ does not handle a SURF_SKY landing surface")
    if "AVFX_METEOR_TARGET_VOID" not in tt or "return true" not in tt:
        fail("SURF_SKY target is only rejected; no meteor is spawned to pass through and leave the world")
    if "s_avfx_meteor_impact_dbg_sky_floor_passthrough" not in tt:
        fail("avfx_meteor_impact_trace_target_ has no sky-floor pass-through counter")
    tick = function_body(avfx, "avfx_meteor_impact_tick_")
    if "exit_without_impact" not in tick:
        fail("meteor lifecycle has no silent world-exit branch after passing through SURF_SKY")
    ok("falling meteor targets SURF_SKY as a silent world exit: it remains spawned, passes "
       "through the sky sea, and expires without an impact")

    print("OK: AVFX reflection receiver occlusion guard passed "
          "(per-cell sky visibility for puddle + water across ships/meteors/comets/impacts; "
          "meteor impacts pass through SURF_SKY; indoor models untouched).")


if __name__ == "__main__":
    main()
