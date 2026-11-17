#!/usr/bin/env python3
"""Guard puddle/water alias replay texture and native-WGL state safety."""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MESH = ROOT / "src" / "refresh" / "mesh.c"
MIRROR = ROOT / "src" / "refresh" / "avfx_mirror_surfaces.c"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="ignore") if path.exists() else ""


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", source, re.DOTALL)
    if not match:
        return ""
    start = source.find("{", match.start())
    depth = 0
    for index in range(start, len(source)):
        char = source[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1:index]
    return ""


def without_comments(source: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.DOTALL)


def main() -> int:
    errors: list[str] = []
    mesh = read(MESH)
    mirror = read(MIRROR)
    if not mesh:
        errors.append("missing src/refresh/mesh.c")
    if not mirror:
        errors.append("missing src/refresh/avfx_mirror_surfaces.c")

    # Direct and liquid-reflected part tint must make the same skin decision.
    # Fullbright/debug tint may use white; ordinary part colouring must multiply
    # the real player skin instead of replacing it with a flat colour map.
    policy = "q2prox_part_tint_force_white_"
    if not function_body(mesh, policy):
        errors.append("shared direct/reflected part-tint skin policy missing")
    if mesh.count(f"{policy}(") < 3:  # definition + direct + liquid replay
        errors.append("direct and liquid part-tint paths do not share skin policy")

    reflect = function_body(mesh, "draw_puddle_model_reflection")
    if not reflect:
        errors.append("draw_puddle_model_reflection missing")
    else:
        if "mr_part_tint ? TEXNUM_WHITE" in reflect:
            errors.append("liquid part-tint still unconditionally replaces the player skin")
        if "q2prox_reflect_saved_alpha" not in reflect:
            errors.append("liquid reflection still lacks exact shared-tess alpha restoration")
        # Celestial ships live on the far sky shell.  Their direct path uses
        # fog_bits_sky; replaying them with world fog replaces the entire skin
        # with a flat fog texel and looks like an untextured ship in BSP water.
        if "RF_AVFX_SKY_CROSS" not in reflect or "glr.fog_bits_sky" not in reflect:
            errors.append("liquid ship replay does not preserve sky-fog skin visibility")
        reflect_code = without_comments(reflect)
        pointer_pos = max(
            reflect_code.rfind("qglVertexAttribPointer"),
            reflect_code.rfind("tex_coord_pointer"),
        )
        lock_pos = reflect_code.find("GL_LockArrays")
        draw_pos = reflect_code.find("qglDrawElements")
        unlock_pos = reflect_code.find("GL_UnlockArrays")
        if min(pointer_pos, lock_pos, draw_pos, unlock_pos) < 0:
            errors.append("liquid replay lock/draw boundary is incomplete")
        elif not pointer_pos < lock_pos < draw_pos < unlock_pos:
            errors.append("liquid replay mutates client arrays while GL_EXT arrays are locked")
        restore_alpha_pos = reflect_code.find("q2prox_reflect_saved_alpha", unlock_pos)
        if restore_alpha_pos < unlock_pos:
            errors.append("liquid replay does not restore shared tess alpha after unlock")

    # CPU-tess draws use CPU index pointers. Every rebind after the private mask
    # VAO must restore EBO=0 on CLIENT_VA, or upload/bind the dynamic EBO on the
    # VBO backend; leaving the model EBO bound turns the pointer into an offset.
    index_helper = function_body(mesh, "mesh_bind_cpu_tess_indices")
    for token in (
        "QGL_CAP_CLIENT_VA",
        "GL_ELEMENT_ARRAY_BUFFER, 0",
        "gl_static.index_buffer",
        "qglBufferData",
    ):
        if token not in index_helper:
            errors.append(f"CPU-tess index authority missing: {token}")
    for rebind_name in (
        "q2prox_rebind_md2_reflection_arrays",
        "q2prox_rebind_md5_reflection_arrays",
    ):
        rebind = function_body(mesh, rebind_name)
        if "mesh_bind_cpu_tess_indices" not in rebind:
            errors.append(f"{rebind_name} can leave the model EBO on a CPU-index draw")

    alias_draw = without_comments(function_body(mesh, "draw_alias_mesh"))
    if alias_draw.count("draw_puddle_model_reflection(") != 1:
        errors.append("liquid reflection draw must have one authoritative replay site")
    call_pos = alias_draw.find("draw_puddle_model_reflection(")
    branch_pos = alias_draw.rfind("if (q2prox_puddle_reflect_late_replay)", 0, call_pos)
    if branch_pos < 0 or "GL_LockArrays" in alias_draw[branch_pos:call_pos]:
        errors.append("outer alias replay still locks arrays before reflection state setup")

    restore = function_body(mesh, "q2prox_reflect_restore_gl_state")
    if "GL_RestoreEngineVertexArrays();" not in restore:
        errors.append("liquid reflection exit does not restore the physical engine VAO")

    # Mirror receivers finish on a private VAO. The direct entity list follows
    # immediately, so the physical engine VAO must be rebound before the cache is
    # set to VA_NONE; cache invalidation alone causes WGL player-colour flicker.
    mirror_draw = function_body(mirror, "R_AvfxMirrorSurfaces_Draw")
    physical_restore = mirror_draw.rfind("GL_RestoreEngineVertexArrays();")
    final_timer = mirror_draw.rfind("GL_GpuTimerEnd()")
    draw_us = mirror_draw.find("r_ms.draw_us", final_timer)
    if min(physical_restore, final_timer, draw_us) < 0 \
            or not final_timer < physical_restore < draw_us:
        errors.append("mirror receiver exit leaves its private VAO active for direct models")

    if errors:
        print("AVFX liquid model reflection replay contract: FAIL")
        for error in errors:
            print(f"  - {error}")
        return 1
    print("AVFX liquid model reflection replay contract: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
