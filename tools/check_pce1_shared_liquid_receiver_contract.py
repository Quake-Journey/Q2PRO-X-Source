#!/usr/bin/env python3
"""Static contract for the PCE-1 shared puddle reflection receiver.

This deliberately checks architecture, not pixels.  Rain puddles and Contact
blood may have different colour/material controls, but they must share one
receiver eligibility rule and one model-reflection setup.  A steep/vertical
receiver must be rejected before any SSR ray march or stencil/model replay.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "inc/common/q2prox_liquid_reflection.h"
CLIENT_RAIN = ROOT / "src/client/avfx.c"
CLIENT_CONTACT = ROOT / "src/client/avfx_contact.c"
REFRESH_CONTACT = ROOT / "src/refresh/avfx_contact.c"
MESH = ROOT / "src/refresh/mesh.c"
WORLD = ROOT / "src/refresh/world.c"
GL_HEADER = ROOT / "src/refresh/gl.h"
SHADER = ROOT / "src/refresh/shader.c"
SHARED_GLSL = ROOT / "src/refresh/avfx_puddle_ssr_glsl.h"

failures: list[str] = []


def need(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def read(path: Path) -> str:
    need(path.is_file(), f"missing required file: {path.relative_to(ROOT)}")
    return path.read_text(encoding="utf-8") if path.is_file() else ""


def function_body(text: str, name: str) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", text, re.S)
    if not match:
        return ""
    start = match.end() - 1
    depth = 0
    for index in range(start, len(text)):
        char = text[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    return ""


header = read(HEADER)
rain = read(CLIENT_RAIN)
contact = read(CLIENT_CONTACT)
refresh_contact = read(REFRESH_CONTACT)
mesh = read(MESH)
world = read(WORLD)
gl_header = read(GL_HEADER)
shader = read(SHADER)
shared_glsl = read(SHARED_GLSL)

predicate = "Q2PX_PuddleReflectionReceiverEligible"
include = '#include "common/q2prox_liquid_reflection.h"'

need("#define Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z 0.70f" in header,
     "shared receiver threshold is not the immutable rain-puddle 0.70f")
need("Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z_GLSL" in header
     and "Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z)" in header,
     "common header does not stringify the C receiver threshold for GLSL")
need(include in shared_glsl
     and "Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z_GLSL" in shared_glsl,
     "scene SSR does not consume the same common receiver threshold")
need("receiver_normal.z <= 0.70" not in shared_glsl,
     "scene SSR owns a duplicate numeric receiver threshold")
need(re.search(rf"\b{predicate}\s*\([^)]*\).*?"
               r"normal\s*&&\s*normal\[2\]\s*>\s*"
               r"Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z", header, re.S) is not None,
     "shared named receiver predicate is missing or is not strict normal.z > 0.70")

for path, text in ((CLIENT_RAIN, rain), (CLIENT_CONTACT, contact),
                   (REFRESH_CONTACT, refresh_contact), (MESH, mesh)):
    need(include in text,
         f"{path.relative_to(ROOT)} does not include the shared receiver predicate")

need(re.search(r"puddles_on\s*&&\s*"
               rf"{predicate}\(tr\.plane\.normal\)", rain) is not None,
     "rain puddle creation does not use the shared receiver predicate")
need(re.search(r"o->reflection_owner\s*=\s*"
               r"\(s->rec\.kind\s*==\s*Q2PX_STAIN_RECEIVER_SOLID\)\s*&&\s*"
               rf"{predicate}\(s->rec\.normal\)", contact, re.S) is not None,
     "Contact creates reflection ownership without the shared puddle gate")

# PCE-1 2026-08-28 (dispatch C): the reflective view is materialised ONCE per
# submitted frame under the shared predicate; count/export consume that view
# (O(1) accessor, no rescan) instead of revalidating per ordinal.
count_body = function_body(refresh_contact, "R_AvfxContact_ReflectiveStainCount")
overlay_body = function_body(refresh_contact, "R_AvfxContact_ReflectiveStainOverlay")
publish_body = function_body(refresh_contact, "R_AvfxContact_Publish")
need(f"{predicate}(s->normal)" in publish_body
     and "reflective_idx[cr.reflective_count++] = i" in publish_body,
     "Contact reflective view is not built under the shared puddle gate")
need("cr.reflective_count" in count_body,
     "Contact reflective-stain count does not consume the gated view")
need("cr.frame.stains[cr.reflective_idx[ordinal]]" in overlay_body
     and "cr.frame.stain_count" not in overlay_body,
     "Contact reflective-stain export does not consume the gated view (rescan)")
need("0.55f" not in count_body + overlay_body and "0.65f" not in count_body + overlay_body,
     "Contact reflective-stain export still owns a private slope threshold")

receiver_add = function_body(mesh, "q2prox_puddle_reflection_receiver_add")
need(predicate in receiver_add,
     "central model/stencil receiver collector accepts steep/vertical puddles")

bottom_helper = function_body(mesh, "q2prox_alias_receiver_bottom_height")
contact_selector = function_body(mesh, "q2prox_select_contact_puddle_receiver")
rain_selector = function_body(mesh, "q2prox_select_rain_puddle_receiver")
need(bottom_helper and "newframe->bounds" in bottom_helper
     and "oldframe->bounds" in bottom_helper
     and "q2prox_alias_local_to_world" in bottom_helper
     and "DotProduct" in bottom_helper,
     "model receiver bottom is not computed from unioned frame bbox corners")
need("q2prox_alias_receiver_bottom_height(model" in contact_selector,
     "Contact selector does not use the actual alias-model bottom")
need("q2prox_alias_receiver_bottom_height(model" in rain_selector,
     "rain selector does not use the actual alias-model bottom")
need("42.0f" in contact_selector,
     "Contact selector lost its pre-refactor 42-unit maximum band")

need("cross(dFdx(v_world_pos), dFdy(v_world_pos))" in shader,
     "rain scene SSR does not pass the actual BSP surface normal")
need("vec3 puddle_n   = vec3(0.0, 0.0, 1.0)" not in shader,
     "rain scene SSR still passes a synthetic horizontal normal")

setup = function_body(mesh, "q2prox_setup_puddle_model_reflection")
need(setup,
     "shared puddle model-reflection setup is missing")
need("q2prox_reflect_contact_mode" in setup,
     "shared puddle model-reflection setup has no Contact data-provider branch")
need(predicate in setup,
     "shared puddle model-reflection setup does not enforce receiver eligibility")
need("q2prox_setup_contact_model_reflection" not in mesh,
     "parallel Contact model-reflection setup still exists")
need("contact_mode ? 42.0f : 40.0f" in setup,
     "shared model setup does not preserve Contact 42/rain 40 height bands")
# PCE-1 2026-08-28 (dispatch A): blood is a dark liquid - its mirrored figure
# is a faint sheen (actor 0.30 / item 0.42), rain keeps 0.55 / 1.0 of 0.90.
need(re.search(r"contact_mode\s*\?\s*\(is_actor\s*\?\s*0\.30f\s*:\s*0\.42f\)"
               r"\s*:\s*0\.90f\s*\*\s*\(is_actor\s*\?\s*0\.55f\s*:\s*1\.0f\)",
               setup, re.S) is not None,
     "shared model setup does not preserve exact per-material actor/item alpha")

shared_draw = function_body(mesh, "q2prox_draw_puddle_model_reflections")
rain_draw = function_body(mesh, "R_AvfxDrawPuddleModelReflections")
contact_draw = function_body(mesh, "R_AvfxDrawContactBloodModelReflections")
need("q2prox_alias_capture_replay_layers_" in shared_draw,
     "shared puddle model-reflection replay body is missing")
need("q2prox_draw_puddle_model_reflections(false)" in rain_draw,
     "rain wrapper bypasses the shared puddle replay engine")
need("q2prox_draw_puddle_model_reflections(true)" in contact_draw,
     "Contact wrapper bypasses the shared puddle replay engine")
need("q2prox_alias_capture_replay_layers_" not in rain_draw + contact_draw,
     "rain or Contact wrapper still owns a duplicate replay implementation")

candidate = function_body(mesh, "q2prox_liquid_receiver_candidate_")
rain_collect = function_body(mesh, "q2prox_puddle_reflection_collect_receivers")
contact_collect = function_body(mesh, "q2prox_collect_contact_puddle_receivers")
need(candidate and "plane_slop" in candidate and "local_radius" in candidate
     and "CM_BoxTrace" in candidate and "tr.fraction < 0.92f" in candidate,
     "shared finite-liquid candidate lacks plane/reach/BSP barrier policy")
need("q2prox_liquid_receiver_candidate_" in rain_collect,
     "rain collector bypasses the shared finite-liquid candidate policy")
need("q2prox_liquid_receiver_candidate_" in contact_collect,
     "Contact collector bypasses the shared finite-liquid candidate policy")
need(re.search(r"q2prox_liquid_receiver_candidate_\(\s*preferred,\s*NULL,"
               r".*?return 0;.*?q2prox_puddle_reflection_receiver_add\(preferred",
               rain_collect, re.S) is not None,
     "rain preferred receiver bypasses the shared finite-liquid policy")
need(re.search(r"q2prox_liquid_receiver_candidate_\(\s*receiver->preferred,\s*NULL,"
               r".*?return false;.*?q2prox_puddle_reflection_receiver_add\("
               r"receiver->preferred", contact_collect, re.S) is not None,
     "Contact preferred receiver bypasses the shared finite-liquid policy")
need("q2prox_update_puddle_reflection_receiver_from_model" in contact_collect,
     "Contact collector does not use the model-projected local footprint")
need("256.0f * 256.0f" not in contact_collect,
     "Contact collector retains the old fixed 256-unit receiver union")
query_lightpoint = function_body(world, "GL_QueryLightPoint")
need("bool GL_QueryLightPoint(const vec3_t origin);" in gl_header,
     "geometry-only lightpoint query is not declared in the renderer API")
need(query_lightpoint and "memset(&glr.lightpoint" in query_lightpoint
     and "return glr.lightpoint.surf != NULL" in query_lightpoint,
     "geometry-only lightpoint query does not clear stale receiver state")
need("GL_QueryLightPoint" in contact_selector
     and "GL_LightPoint(" not in contact_selector
     and "receiver->contact_surf = glr.lightpoint.surf" in contact_selector,
     "Contact selector does not use a fresh authoritative BSP contact")
for name in ("q2prox_prepare_ship_reflection_batch",
             "q2prox_select_rain_puddle_receiver",
             "q2prox_celestial_stamp_puddle_receiver",
             "q2prox_celestial_setup_puddle_planet_receiver"):
    body = function_body(mesh, name)
    need("GL_QueryLightPoint" in body and "GL_LightPoint(" not in body,
         f"{name} can consume a stale fullbright lightpoint")
need("q2prox_alias_reflection_near_factor" not in mesh,
     "liquid reflection reintroduced a camera-angle global-alpha near guard")

puddle_mask = function_body(mesh, "draw_puddle_reflection_face_mask")
need("q2prox_reflect_next_stencil_tag" not in puddle_mask
     and "Q2PROX_STENCIL_BIT_PUDDLE_REFLECT" in puddle_mask
     and "q2prox_reflect_stencil_tag = 0" in puddle_mask
     and "clear ? GL_ZERO : GL_REPLACE" in puddle_mask,
     "rain/Contact mask is not an exact paired bit-0x02 stamp/un-stamp")
need("clear && q2prox_reflect_scissor_owned" not in puddle_mask,
     "late rain/Contact replay still skips its physical stencil un-stamp")

draw_body = function_body(mesh, "draw_alias_mesh")
if draw_body:
    need(re.search(r"q2prox_reflect_water_mode\s*\?\s*"
                   r"q2prox_setup_water_model_reflection.*?:\s*"
                   r"q2prox_setup_puddle_model_reflection", draw_body, re.S) is not None,
         "alias replay does not route rain and Contact through one puddle setup")

for name in ("q2prox_collect_all_visible_puddles",
             "q2prox_find_puddle_under_model",
             "q2prox_find_ship_reflection_puddle",
             "q2px_dynamic_puddle_planes_"):
    body = function_body(mesh, name)
    need(body, f"cannot inspect reflective receiver path {name}")
    need(predicate in body or "q2prox_puddle_reflection_receiver_add" in body,
         f"{name} has no shared puddle eligibility enforcement")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}")
    print(f"PCE-1 shared liquid receiver contract: FAIL ({len(failures)})")
    sys.exit(1)

print("PCE-1 shared liquid receiver contract: PASS")
