#!/usr/bin/env python3
"""Source contract for the one rain/Contact scene-SSR kernel.

Rain puddles and Contact blood keep independent material colour, Fresnel,
strength and user controls.  Projection, packed-depth decoding, LOD-scaled
marching, strict hit/miss, refinement, edge rejection and optical distortion
must have exactly one source of truth, injected into both shader builders.

Run: python tools/check_avfx_shared_puddle_ssr_contract.py
"""

from __future__ import annotations

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER_REL = "src/refresh/avfx_puddle_ssr_glsl.h"
RECEIVER_HEADER_REL = "inc/common/q2prox_liquid_reflection.h"
HEADER_INCLUDE = '#include "avfx_puddle_ssr_glsl.h"'
RECEIVER_INCLUDE = '#include "common/q2prox_liquid_reflection.h"'
RECEIVER_LIMIT = "Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z_GLSL"
LITERAL = "Q2PX_AVFX_PUDDLE_SSR_GLSL"
FUNCTION = "q2px_avfx_puddle_ssr"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8", errors="strict")


def require(condition: bool, message: str, errors: list[str]) -> None:
    if not condition:
        errors.append(message)


def between(text: str, start: str, end: str, label: str) -> str:
    start_at = text.find(start)
    if start_at < 0:
        raise ValueError(f"{label}: start marker not found: {start}")
    end_at = text.find(end, start_at + len(start))
    if end_at < 0:
        raise ValueError(f"{label}: end marker not found: {end}")
    return text[start_at:end_at]


def main() -> int:
    errors: list[str] = []
    shader = read("src/refresh/shader.c")
    contact = read("src/refresh/avfx_contact.c")
    receiver_header = read(RECEIVER_HEADER_REL)
    header_path = ROOT / HEADER_REL

    require(header_path.exists(), f"missing shared GLSL source: {HEADER_REL}", errors)
    if not header_path.exists():
        print("AVFX shared puddle SSR contract: RED")
        for error in errors:
            print("  - " + error)
        return 1

    header = header_path.read_text(encoding="utf-8", errors="strict")

    # The C receiver predicate and generated GLSL gate must stringify the same
    # immutable token.  A second numeric literal here would silently allow the
    # scene and model paths to drift apart.
    require("#define Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z 0.70f"
            in receiver_header,
            "shared C receiver threshold is not the immutable 0.70f", errors)
    require(RECEIVER_LIMIT in receiver_header,
            "common receiver header does not expose the GLSL stringified threshold",
            errors)
    require("Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z)" in receiver_header,
            "GLSL threshold is not derived from the C threshold token", errors)
    require(RECEIVER_INCLUDE in header,
            "shared GLSL kernel does not include the common receiver threshold",
            errors)
    require(RECEIVER_LIMIT in header,
            "shared GLSL gate does not consume the common stringified threshold",
            errors)
    require("receiver_normal.z <= 0.70" not in header,
            "shared GLSL kernel owns a duplicate raw receiver threshold", errors)

    # One header-only literal is the sole implementation seam.  Both generated
    # shader sources must embed it, so their binary-cache keys also own the exact
    # implementation bytes that were compiled.
    require(header.count(f"#define {LITERAL}") == 1,
            "shared header must define exactly one GLSL literal", errors)
    require(header.count(FUNCTION + "(") == 1,
            "shared header must define exactly one SSR function", errors)
    require(shader.count(HEADER_INCLUDE) == 1,
            "generic rain shader builder must include the shared header once", errors)
    require(contact.count(HEADER_INCLUDE) == 1,
            "Contact shader builder must include the shared header once", errors)
    require(shader.count(LITERAL) == 1,
            "rain shader builder must inject the shared literal exactly once", errors)
    require(contact.count(LITERAL) == 1,
            "Contact decal shader must inject the shared literal exactly once", errors)

    try:
        rain_body = between(
            shader,
            "if (bits & GLS_AVFX_PUDDLE) {",
            "if (bits & GLS_AVFX_MODEL_MIRROR)",
            "rain puddle fragment body",
        )
        contact_body = between(
            contact,
            "static const char cc_decal_fs[] =",
            "static const char cc_wound_fs[] =",
            "Contact decal fragment body",
        )
    except ValueError as exc:
        errors.append(str(exc))
        rain_body = ""
        contact_body = ""

    require(rain_body.count(FUNCTION + "(") == 1,
            "rain puddle material must call the shared SSR function once", errors)
    require(contact_body.count(FUNCTION + "(") == 1,
            "Contact blood material must call the shared SSR function once", errors)
    for token in ("u_avfx_puddle_reflect_color, u_avfx_puddle_depth",
                  "m_avfx_reflect_vp", "v_world_pos, refl_dir, puddle_n"):
        require(token in rain_body,
                f"rain caller lost snapshot/kernel input mapping: {token}", errors)
    require("cross(dFdx(v_world_pos), dFdy(v_world_pos))" in rain_body,
            "rain caller does not derive the shared-kernel receiver normal from "
            "the actual BSP surface", errors)
    require("vec3 puddle_n   = vec3(0.0, 0.0, 1.0)" not in rain_body,
            "rain caller still passes a synthetic horizontal receiver normal",
            errors)
    for token in ("u_reflect_color, u_reflect_depth, u_reflect_vp",
                  "v_world, rd, wn, u_view_origin"):
        require(token in contact_body,
                f"Contact caller lost snapshot/kernel input mapping: {token}", errors)

    # Contact has an owner flag, not a private floor threshold.  The fixed
    # >0.70 receiver rule belongs to the one kernel (and the shared C predicate)
    # so the two render paths cannot drift independently again.
    require("rough > 0.0" in contact_body,
            "Contact must retain only its reflection-owner material gate", errors)
    for token in ("wn.z >", "wn.z <", "v_receiver_normal.z"):
        require(token not in contact_body,
                f"Contact reintroduced an independent receiver threshold: {token}",
                errors)

    # The callers own composition only.  These identifiers/patterns are the old
    # duplicated trace and animated-sample implementations and must live solely
    # in the shared header after this change.
    duplicate_tokens = (
        "ssr_prev_t",
        "ssr_refine",
        "for (int si = 1",
        "1.0/65025.0",
        "u_reflect_vp * vec4",
        "m_vp * vec4(sp",
        "m_vp, v_world_pos",
        "u_depth_proj.w * clamp",
        "u_time * clamp(u_avfx_reflect_distort2.x",
    )
    for token in duplicate_tokens:
        require(token not in rain_body,
                f"rain body still duplicates shared SSR logic: {token}", errors)
        require(token not in contact_body,
                f"Contact body still duplicates shared SSR logic: {token}", errors)

    # Accepted rain semantics, expressed as independent source-contract facts.
    semantic_tokens = (
        "sampler2D color_tex",
        "sampler2D depth_tex",
        "mat4 snapshot_vp",
        "vec3 world_pos",
        "vec3 reflected_dir",
        "vec3 receiver_normal",
        "vec3 view_origin",
        "float z_near",
        "float z_far",
        "int quality",
        "float lod_world_units",
        "float march_quality",
        "vec2 distort_uv_scale",
        "float distort_speed",
        "float time_seconds",
        "18 + q * 24",
        "11.0 - float(q) * 2.0",
        "46.0 - float(q) * 9.0",
        "4 + q * 2",
        "si <= 90",
        "snapshot_vp * vec4",
        "vec3(1.0, 1.0/255.0, 1.0/65025.0)",
        "scene_win >= 0.99995",
        "delta > 0.0 && delta < thickness",
        "sb < 10",
        "lod_world_units * 0.70",
        "sin(warp_pos.x*0.045",
        "cos(warp_pos.y*0.045",
        "texture(color_tex, sample_uv).rgb",
    )
    for token in semantic_tokens:
        require(token in header, f"shared kernel missing accepted semantic: {token}", errors)

    # A miss is a literal zero contribution, and the colour source is not read
    # until after that gate.  This prevents any fallback panel from returning.
    miss = re.search(
        r"if\s*\(found\s*<\s*0\.5\)\s*return\s+vec4\(0\.0\)\s*;",
        header,
    )
    require(miss is not None, "shared kernel strict miss must return vec4(0.0)", errors)
    if miss is not None:
        require(header.find("texture(color_tex, sample_uv).rgb") > miss.end(),
                "shared kernel samples colour before the strict miss gate", errors)

    receiver_gate_at = header.find("receiver_normal.z <=")
    receiver_limit_at = header.find(RECEIVER_LIMIT, receiver_gate_at)
    receiver_return_at = header.find("return vec4(0.0)", receiver_gate_at)
    require(receiver_gate_at >= 0 and receiver_limit_at > receiver_gate_at
            and receiver_return_at > receiver_limit_at,
            "shared kernel must reject receiver_normal.z at the common threshold",
            errors)
    if receiver_gate_at >= 0 and receiver_limit_at > receiver_gate_at:
        march_at = header.find("for (int si = 1")
        require(march_at >= 0 and receiver_limit_at < march_at,
                "hard receiver gate must execute before the ray march", errors)

    # Material ownership remains outside the deep kernel.
    for token in ("fresnel", "u_avfx_scene_reflect.x", "pud_gate",
                  "diffuse.rgb = mix"):
        require(token in rain_body, f"rain material composition moved/lost: {token}", errors)
    # PO round 2026-08-28: blood composes the reflection as an ADDITIVE surface
    # lift (`col += rw * lift`, lift = max(ssr - col, 0)), never a mix that can
    # darken the pigment.
    for token in ("fresnel", "u_reflect_params.x", "refl_w = rw * clamp(ssr.a, 0.0, 1.0)",
                  "u_pass > 0.5"):
        require(token in contact_body,
                f"Contact material composition moved/lost: {token}", errors)
    for token in ("u_avfx_scene_reflect", "u_reflect_params", "pud_gate", "fresnel"):
        require(token not in header,
                f"shared kernel improperly owns material policy: {token}", errors)

    if errors:
        print("AVFX shared puddle SSR contract: RED")
        for error in errors:
            print("  - " + error)
        return 1

    print(
        "AVFX shared puddle SSR contract: GREEN "
        "(one literal/function, strict miss, accepted rain trace/LOD/refine/edge/warp, "
        "independent rain and Contact composition)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
