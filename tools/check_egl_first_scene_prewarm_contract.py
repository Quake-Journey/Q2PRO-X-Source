#!/usr/bin/env python3
"""Release guard for EGL first-scene and flashlight receiver prewarm.

ANGLE can defer backend executable creation until an indexed draw reaches the
exact framebuffer output layout.  The loading pass therefore has to predict
the first active AVFX layout and issue one real ordinary-BSP flashlight draw.
Both additions are EGL-only; native WGL keeps its accepted prewarm path.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/refresh/main.c").read_text(encoding="utf-8")
TESS = (ROOT / "src/refresh/tess.c").read_text(encoding="utf-8")
GL_H = (ROOT / "src/refresh/gl.h").read_text(encoding="utf-8")
AVFX = (ROOT / "src/client/avfx.c").read_text(encoding="utf-8")
AVFX_H = (ROOT / "src/client/avfx.h").read_text(encoding="utf-8")


def body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        return ""
    brace = text.find("{", start + len(signature))
    if brace < 0:
        return ""
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[brace : pos + 1]
    return ""


failures: list[str] = []


def need(ok: bool, why: str) -> None:
    if not ok:
        failures.append(why)


should_emit = body(AVFX, "static bool avfx_should_emit(avfx_effective_t *out)")
warm_scene = body(MAIN, "static bool R_AvfxWarmSkyCompositeFirstDraw(void)")
real_pass = body(MAIN, "static int avfx_warm_real_bsp_pass_(bsp_t *bsp")
prewarm_end = body(MAIN, "void R_ShaderPrewarmEnd(void)")
end_frame = body(MAIN, "void R_EndFrame(void)")
named_step = body(MAIN, "static const char *avfx_warmup_named_do_(int i, bool *pending)")
cloud_draw = body(TESS, "bool GL_AvfxWarmCloudIllumFirstDraw(glStateBits_t *state_out)")

# Loading may inspect configured AVFX consumers only inside the EGL scene-FBO
# bind.  Ordinary loading/gameplay callers retain the strict ca_active gate.
need("static bool s_avfx_configured_prewarm_scope;" in AVFX
     and "void CL_AVFX_SetConfiguredPrewarmScope(bool active)" in AVFX
     and "avfx_should_emit_ex_(out, !s_avfx_configured_prewarm_scope)" in should_emit,
     "configured-consumer prewarm scope or strict runtime wrapper is missing")
need("void CL_AVFX_SetConfiguredPrewarmScope(bool active);" in AVFX_H,
     "configured-consumer prewarm scope is not declared in the client API")
need(re.search(
        r"if \(gl_config\.ver_es\)\s*"
        r"CL_AVFX_SetConfiguredPrewarmScope\(true\);\s*"
        r"GL_BindFramebuffer\(\);\s*"
        r"if \(gl_config\.ver_es\)\s*"
        r"CL_AVFX_SetConfiguredPrewarmScope\(false\);",
        warm_scene) is not None,
     "scene output-layout prediction is not narrowly bracketed and EGL-only")

# Resource setup may unbind FBO_SCENE.  Every production warm draw must return
# to the exact predicted scene target before the batch chooses draw buffers.
need("GLuint scene_warm_fbo = 0;" in warm_scene
     and "glr.render_scale_path == RS_PATH_TILED" in warm_scene
     and "GL_BindFramebufferTracked(GL_FRAMEBUFFER, glr.scale_fbo);" in warm_scene
     and "else if (glr.framebuffer_bound)" in warm_scene
     and "scene_warm_fbo = gls.framebuffer;" in warm_scene
     and "GL_BindFramebufferTracked(GL_FRAMEBUFFER, scene_warm_fbo);" in warm_scene
     and "glr.framebuffer_bound = true;" in warm_scene
     and "gls.drawbuffers_dirty = true;" in warm_scene,
     "real BSP prewarm does not restore the predicted EGL scene target")

# Existing six-pass Surface Materials/WGL architecture is unchanged.  The
# ordinary flashlight receiver is a seventh draw reached only on EGL.
need("for (int pass = 0; pass < 6; pass++)" in warm_scene,
     "accepted six-pass base prewarm loop changed")
need("const bool surfmat_pass = pass >= 2 && pass < 6;" in real_pass,
     "ordinary flashlight draw can enter Surface Materials replay ownership")
need("pass == 6" in real_pass
     and "const bool force_flashlight_receiver = gl_config.ver_es && pass == 6;" in real_pass
     and "avfx_flashlight_color_intensity[3] = 1.0f;" in real_pass
     and "saved_flashlight_intensity" in real_pass,
     "exact ordinary-BSP flashlight receiver draw is missing or not restored")
receiver_call = warm_scene.find(
    "avfx_warm_real_bsp_pass_(\n                    bsp, targeti, fogi, 6,")
receiver_gate = warm_scene.rfind("if (gl_config.ver_es) {", 0, receiver_call)
receiver_body = body(warm_scene[receiver_gate:], "if (gl_config.ver_es)")
receiver_scope_end = warm_scene.find("if (mirror_warm_target)", receiver_call)
need(0 <= receiver_gate < receiver_call < receiver_scope_end
     and "bsp, targeti, fogi, 6," in receiver_body,
     "seventh receiver draw is not locally EGL-gated")
# A gameplay switch must be ready even if initially off.  Only construction
# gates request scene preparation; the switch itself retains normal persistence.
need('Cvar_FindVar("cl_avfx_flashlight")' not in warm_scene
     and "flashlight_receiver_wanted" not in warm_scene
     and '"cl_avfx_flashlight",' not in body(
         MAIN, "static void avfx_warmup_install_cvar_hooks_(void)"),
     "off-at-load light must be prepared without rearming loading on each toggle")
need('pw_sky9_note_("flashlight-world"' in warm_scene
     and "s_pw_real_frag_coverage[2][2][7]" in MAIN
     and 'real_frag flashlight: scene[clear=%d fog=%d]' in MAIN,
     "flashlight receiver draw lacks fragment-coverage diagnostics")

# The first real lightning cloud overlay must not escape into gameplay.  The
# warm draw uses the exact FAN8 production emitter and forced bloom-shell key,
# and is unreachable on native WGL.
need("bool GL_AvfxWarmCloudIllumFirstDraw(glStateBits_t *state_out);" in GL_H
     and "GL_DrawAvfxOverlayPass(AVFX_OVERLAY_CLOUD_ILLUM, true, bits, false);" in cloud_draw,
     "exact cloud-illumination overlay warm-draw API is missing")
need("if (!gl_config.ver_es" in cloud_draw
     and "GLS_BLOOM_GENERATE" in cloud_draw
     and "GLS_BLOOM_SHELL" in cloud_draw
     and "GLS_HDR_LIGHTNING_PEAK" in cloud_draw
     and "GL_ShaderBinarySaveCurrentStateBitsPostDraw(bits);" in cloud_draw,
     "cloud-illumination draw is not EGL-only or does not persist the exact bloom-shell state")
need("if (gl_config.ver_es && scene_warm_fbo)" in warm_scene
     and "GL_AvfxWarmCloudIllumFirstDraw(&cloud_illum_state)" in warm_scene
     and 'pw_sky9_note_("cloud illumination"' in warm_scene,
     "cloud-illumination real draw is not owned by the EGL scene preparation")

# If ANGLE still materialises an exact first-PVS executable, cover the wait
# with the preparation helper through a successful Present.  WGL never arms it.
need("gl_config.ver_es && s_pw_include_avfx" in prewarm_end
     and "gl_static.world.cache" in prewarm_end
     and "R_AvfxSurfaceMaterials_Requested" not in prewarm_end,
     "first-scene helper is not general AVFX+EGL or is still surfmat-specific")
need("present.ok && s_pw_first_scene_heartbeat_active" in end_frame
     and "shader_prewarm_blocking_heartbeat_(false, NULL)" in end_frame,
     "first-scene helper is not released only after successful Present")
need(len(re.findall(
        r"if \(!gl_config\.ver_es\)\s*"
        r"shader_prewarm_blocking_heartbeat_\(false, NULL\);",
        named_step)) == 3,
     "late named steps can close the EGL preparation helper before End/Present")

for failure in failures:
    print(f"EGL FIRST-SCENE PREWARM: {failure}")
print(f"==== EGL first-scene prewarm: 15 checks, {len(failures)} failures")
sys.exit(1 if failures else 0)
