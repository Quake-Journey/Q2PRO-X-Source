#!/usr/bin/env python3
"""Static regression guard for the AVFX flashlight occlusion/state boundary."""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/refresh/main.c").read_text(encoding="utf-8")
AVFX = (ROOT / "src/client/avfx.c").read_text(encoding="utf-8")
SHADER = (ROOT / "src/refresh/shader.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        print(f"FLASHLIGHT OCCLUSION CONTRACT: RED {message}")
        sys.exit(1)


pass_start = MAIN.index("void R_AvfxFlashlightShadowPass(void)")
pass_end = MAIN.index("void R_AvfxFlashlightShadowBindForWorld(void)", pass_start)
shadow_pass = MAIN[pass_start:pass_end]

build_start = MAIN.index("static GLenum R_AvfxBuildFlashlightFBO_")
build_end = MAIN.index("static void R_AvfxDeleteFlashlightObjects_", build_start)
fbo_builder = MAIN[build_start:build_end]
require("const GLuint saved_fbo = gls.framebuffer" in fbo_builder and
        "GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo)" in fbo_builder,
        "legacy EGL FBO allocation does not preserve the caller's scene target")

require("R_AvfxFlashlightShadowDrawWorld_" in shadow_pass,
        "static BSP world is absent from the flashlight occlusion map")
require("qglColorMask(GL_TRUE, GL_TRUE, GL_FALSE, GL_FALSE)" in shadow_pass,
        "mandatory BSP depth lane is not isolated in RG")
require("qglColorMask(GL_FALSE, GL_FALSE, GL_TRUE, GL_TRUE)" in shadow_pass,
        "optional dynamic-caster depth lane is not isolated in BA")
require("qglClear(GL_DEPTH_BUFFER_BIT)" in shadow_pass,
        "dynamic lane does not get an independent depth clear")

restore_fbo = shadow_pass.rfind(
    "GL_BindFramebufferTracked(GL_FRAMEBUFFER, prev_fbo)")
restore_arrays = shadow_pass.rfind("GL_RestoreEngineVertexArrays()")
restore_state = shadow_pass.rfind("GL_StateBits(GLS_DEFAULT)")
require(0 <= restore_fbo < restore_arrays < restore_state,
        "renderer state is re-emitted before the scene FBO/VAO is restored")
require(shadow_pass.index("GLuint prev_fbo = gls.framebuffer") <
        shadow_pass.index("R_AvfxAllocFlashlightShadowFBO"),
        "scene target is captured only after lazy EGL FBO allocation mutates it")
require("gls.drawbuffers_dirty = true" in shadow_pass[restore_fbo:],
        "private draw-buffer routing is not invalidated after FBO restore")
require("qglClearColor(Vector4Unpack(gl_static.clearcolor))" in
        shadow_pass[restore_fbo:restore_arrays],
        "private white clear colour leaks into the restored scene target")

refresh_start = AVFX.index("void CL_AVFX_RefreshFlashlightShadows(void)")
refresh_end = AVFX.index("bool CL_AVFX_FlashlightShadowEntityAccepted", refresh_start)
refresh = AVFX[refresh_start:refresh_end]
require("if (!cl_avfx_flashlight_shadows || !cl_avfx_flashlight_shadows->integer)\n        return;" not in refresh,
        "disabling dynamic shadows also disables mandatory BSP occlusion")
require("dynamic_casters" in refresh,
        "dynamic caster cvar is not separated from mandatory BSP occlusion")

entity_start = AVFX.index("void CL_AVFX_AddFlashlightEntityLight")
entity_end = AVFX.index("static inline void avfx_apply_flashlight_boost", entity_start)
entity_light = AVFX[entity_start:entity_end]
require("CM_BoxTrace" in entity_light and "MASK_SOLID" in entity_light,
        "entity flashlight lift ignores BSP line of sight")

emit_start = AVFX.index("static void avfx_emit_flashlight_dlight(void)",
                        AVFX.index("static void avfx_emit_flashlight_dlight(void)") + 1)
emit_end = AVFX.index("bool CL_AVFX_IsFlashlightDlight", emit_start)
require("V_AddLight" not in AVFX[emit_start:emit_end],
        "unoccluded radial flashlight dlight still crosses BSP")

require("q2prox_avfx_flashlight_unpack_world_depth" in SHADER,
        "receiver does not decode mandatory BSP depth")
require("q2prox_avfx_flashlight_unpack_dynamic_depth" in SHADER,
        "receiver does not decode optional dynamic depth")
require("world_vis" in SHADER and "dynamic_vis" in SHADER,
        "receiver does not keep BSP and dynamic visibility independent")

coverings_start = SHADER.index("static void write_surface_coverings_fragment")
coverings_end = SHADER.index("static void write_fragment_shader", coverings_start)
coverings_writer = SHADER[coverings_start:coverings_end]
require("if (bits & GLS_AVFX_FLASHLIGHT_WORLD)\n"
        "        write_avfx_flashlight_world_lift(buf);" in coverings_writer,
        "compact EGL Surface Coverings skip the shared flashlight world lift")
require("write_avfx_flashlight_local_helpers(buf, true,\n"
        "                                                    gl_config.ver_es, true);" in SHADER,
        "compact EGL Surface Coverings omit their flashlight helper prelude")
require(SHADER.count("write_avfx_flashlight_world_lift(buf);") >= 2,
        "ordinary BSP and compact Coverings do not share one flashlight lift")
schema = re.search(r"#define\s+SHBIN_SCHEMA_VER\s+(\d+)u", SHADER)
require(schema is not None and int(schema.group(1)) >= 184,
        "shader cache schema still accepts pre-Coverings flashlight binaries")

print("FLASHLIGHT OCCLUSION CONTRACT: GREEN")
