#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Focused RED guard for Surface Volumes crossing a BSP sky ceiling.

The semantic is deliberately narrower than the broad Surface Volumes guard:

* SURF_SKY ends collision clearance, but not an authored plume;
* the direct sky half is drawn immediately after GL_DrawWorld's GPU timer, so
  all celestial overlays exist but no bmodel/Grass/opaque entity can be painted
  over by a late depth-off pass;
* the direct late pass becomes a depth-tested GL_NOTEQUAL world half only when
  that exact drawframe really submitted the early half;
* a mirror capture has the same split around alias replay, with a consumed
  per-capture success ticket rather than a drawframe-only latch;
* receiver reflections remain one caller-owned stencil pass.

This is a deterministic source/fixture contract.  It does not launch Q2 and it
does not replace ly's final visual acceptance.

Usage:
    python tools/check_avfx_surface_volumes_sky_contract.py
"""

from __future__ import annotations

import os
import re
import sys


REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read(rel: str) -> str:
    with open(os.path.join(REPO, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def body_of(text: str, signature: str) -> str:
    at = text.find(signature)
    if at < 0:
        return ""
    start = text.find("{", at)
    if start < 0:
        return ""
    depth = 0
    for pos in range(start, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[start : pos + 1]
    return ""


def ordered(body: str, *needles: str) -> bool:
    """True only when every literal occurs after the preceding one."""
    at = -1
    for needle in needles:
        at = body.find(needle, at + 1)
        if at < 0:
            return False
    return True


def main() -> int:
    avfx_h = strip_comments(read("src/client/avfx.h"))
    avfx_c = strip_comments(read("src/client/avfx.c"))
    client = strip_comments(read("src/client/avfx_surface_volumes.c"))
    public = strip_comments(read("inc/refresh/refresh.h"))
    renderer_h = strip_comments(read("src/refresh/avfx_surface_volumes.h"))
    renderer = strip_comments(read("src/refresh/avfx_surface_volumes.c"))
    mirror_c = strip_comments(read("src/refresh/avfx_mirror_surfaces.c"))
    mesh_c = strip_comments(read("src/refresh/mesh.c"))
    main_c = strip_comments(read("src/refresh/main.c"))
    world_c = strip_comments(read("src/refresh/world.c"))
    core_gl_h = strip_comments(read("src/refresh/gl.h"))

    failures: list[str] = []
    checks = 0

    def check(ok: bool, message: str) -> None:
        nonlocal checks
        checks += 1
        if not ok:
            failures.append(message)

    # One classifier owns the engine's established SURF_SKY + strict texture
    # last-segment fallback.  Billows and Surface Volumes must not drift apart.
    sky_classifier = body_of(
        avfx_c, "bool CL_AVFX_SurfaceIsSky(const csurface_t *surface)"
    )
    check(
        "bool CL_AVFX_SurfaceIsSky(const csurface_t *surface);" in avfx_h
        and bool(sky_classifier)
        and "SURF_SKY" in sky_classifier
        and "surface->name" in sky_classifier
        and "seg = p + 1" in sky_classifier
        and all(token in sky_classifier for token in ("seg[0]", "seg[1]", "seg[2]")),
        "one public CL_AVFX_SurfaceIsSky owner must keep SURF_SKY + strict last-segment fallback",
    )
    check(
        "avfx_billow_surface_is_sky_" not in avfx_c
        and "sv_surface_is_sky_" not in client
        and "CL_AVFX_SurfaceIsSky(tr.surface)" in avfx_c
        and "CL_AVFX_SurfaceIsSky(tr.surface)" in client,
        "billows and Surface Volumes must call the shared sky classifier; duplicate classifiers are forbidden",
    )
    check(
        "Q_strnlen(name, sizeof(surface->name))" in sky_classifier
        and "seg = p + 1" in sky_classifier
        and "end - seg < 3" in sky_classifier,
        "the texture fallback must be bounded and reject an empty/truncated final segment",
    )

    clearance = body_of(
        client,
        "static float sv_source_clearance_(const vec3_t origin, const vec3_t dir,",
    )
    sky_test = clearance.find("CL_AVFX_SurfaceIsSky(tr.surface)")
    sky_publish = clearance.find("*out_sky_exit = true", sky_test)
    sky_return = clearance.find("return want;", sky_publish)
    solid_shrink = clearance.find("float got =", sky_return)
    check(
        "CM_BoxTrace" in clearance
        and "cl.bsp->nodes" in clearance
        and "CL_Trace" not in clearance,
        "source clearance must remain one generation-time static-BSP trace, never a dynamic/per-frame trace",
    )
    clearance_signature = client[
        client.find("static float sv_source_clearance_(") :
        client.find("{", client.find("static float sv_source_clearance_("))
    ]
    check(
        0 <= sky_test < sky_publish < sky_return < solid_shrink
        and "bool *out_sky_exit" in clearance_signature,
        "SURF_SKY must publish sky_exit and return full travel before ordinary-solid shortening",
    )
    resolve = body_of(client, "static bool sv_resolve_generation_(void)")
    check(
        "o->sky_exit" in resolve
        and "sv_source_clearance_(" in resolve
        and re.search(r"\bbool\s+sky_exit\s*;", public) is not None,
        "the resolved immutable r_avfx_sv_source_t must retain sky_exit; renderer retracing is forbidden",
    )

    fixture = body_of(client, "static void fx_sky_(int variant)")
    publish = body_of(client, "void CL_AvfxSurfaceVolumes_PublishFrame(void)")
    check(
        bool(fixture)
        and "s_fx_sky_slots" in fixture
        and "s_fx_sky_active_slot = slot" in fixture
        and "memcmp(&s_sv, &state_before, sizeof(s_sv)) == 0" in fixture
        and not any(
            token in fixture
            for token in (
                "sv_doc_clear_",
                "sv_doc_touch_",
                "sv_doc_touch_struct_",
                "sv_region_add_",
                "sv_resolve_generation_",
            )
        )
        and "s_fx_sky_active_slot >= 0" in publish
        and "&s_fx_sky_slots[s_fx_sky_active_slot]" in publish,
        "the live sky fixture must publish owned immutable storage without mutating/persisting the player document",
    )

    wanted = body_of(renderer, "bool R_AvfxSurfaceVolumes_SkyPassWanted(void)")
    check(
        "bool R_AvfxSurfaceVolumes_SkyPassWanted(void);" in renderer_h
        and bool(wanted)
        and "R_AvfxSurfaceVolumes_DrawArmed()" in wanted
        and ("s_has_sky_exit" in wanted or "sky_exit" in wanted)
        and not any(
            tok in wanted
            for tok in (
                "CM_BoxTrace",
                "CL_Trace",
                "malloc",
                "calloc",
                "R_AvfxGetSkyVisibility",
                "GL_AvfxForwardSkyVisible",
            )
        ),
        "sky-stencil keepalive must be cached sky_exit + DrawArmed only (no current-view visibility, trace, scan, allocation)",
    )
    keepalive = body_of(main_c, "void R_AvfxSkyStencil_RefreshActiveKeepalive(void)")
    check(
        "R_AvfxSurfaceVolumes_SkyPassWanted()" in keepalive
        and "R_AvfxGetSkyVisibility" not in keepalive
        and "GL_AvfxForwardSkyVisible" not in keepalive,
        "Surface Volumes must keep AVFX_STENCIL_BIT_SKY alive before R_DrawSkyBox",
    )

    # Public wrappers deliberately return success: a merely wanted/armed pass
    # must never authorize NOTEQUAL if selection/upload/submission produced no
    # draw.  The marker is reset per invocation and flips only after the real GL
    # submission.
    sky_api = "bool R_AvfxSurfaceVolumes_DrawSkyPass(void)"
    mirror_sky_api = (
        "bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass("
        "const GLint receiver_scissor[4], int width, int height)"
    )
    check(
        "bool R_AvfxSurfaceVolumes_DrawSkyPass(void);" in renderer_h
        and "bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(" in renderer_h
        and sky_api in renderer
        and "bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(" in renderer,
        "separate bool-returning direct and mirror sky-half APIs are required",
    )
    raw_draw = body_of(renderer, "void R_AvfxSurfaceVolumes_Draw(void)")
    submit_at = raw_draw.find("qglDrawElementsInstanced")
    submitted_at = raw_draw.find("s_draw_submitted_this_call = true", submit_at)
    reset_at = raw_draw.find("s_draw_submitted_this_call = false")
    check(
        0 <= reset_at < submit_at < submitted_at
        and raw_draw.count("qglDrawElementsInstanced") == 1
        and raw_draw.count(
            "sv_upload_index_stream_(s_index_scratch, visible,"
        )
        == 1,
        "one invocation must reset a submission marker, upload once, draw once, then mark real success",
    )

    sky_draw = body_of(renderer, sky_api)
    mirror_sky_draw = body_of(
        renderer, "bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass("
    )
    check(
        ordered(
            sky_draw,
            "s_draw_mode = SV_DRAW_SKY",
            "R_AvfxSurfaceVolumes_Draw()",
            "s_draw_submitted_this_call",
            "s_direct_sky_drawframe = glr.drawframe",
        )
        and "return s_draw_submitted_this_call" in sky_draw,
        "direct sky wrapper must stamp this drawframe only after the early call actually submitted",
    )
    forward_world = body_of(world_c, "void GL_DrawWorld(void)")
    reflected_world = body_of(world_c, "void GL_DrawWorldReflected(")
    mirror_visibility_owner = body_of(mirror_c, "static void ms_capture_plane_(")
    # PO regression 2026-08-15: the classic skyfaces collector reads 0 under
    # the AVFX shader sky path while the SKY stencil is real, so ANY gate on
    # it (GL_AvfxForwardSkyVisible / R_AvfxGetSkyVisibility) is a permanent
    # false zero.  The stencil test is the coverage gate; the early half runs
    # inside GL_DrawWorld at the reference sky-pass seam.
    check(
        "GL_AvfxForwardSkyVisible" not in sky_draw
        and "R_AvfxGetSkyVisibility" not in sky_draw
        and "R_AvfxSkyStencil_DrawTargetAvailable()" in sky_draw
        and "glr.avfx_sky_stencil_alive" in sky_draw
        and ordered(
            forward_world,
            "R_DrawSkyBox()",
            "GL_DrawAvfxMistBillowsSkyPass()",
            "R_AvfxSurfaceVolumes_DrawSkyPass()",
        ),
        "direct sky half must run inside GL_DrawWorld after its own skybox, gated by the stencil and never by the skyfaces collector",
    )
    reflected_sky_cb = body_of(
        mirror_c, "static void ms_reflected_sky_complete_(void *opaque)"
    )
    check(
        "R_DrawSkyBox();" in reflected_world
        and "glr.drawframe = saved_drawframe;\n"
            "        sky_complete(sky_opaque);\n"
            "        glr.drawframe = nested_drawframe;" in reflected_world
        and "R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(" in reflected_sky_cb
        and "R_AvfxGetSkyVisibility" not in reflected_sky_cb
        and "ms_reflected_sky_complete_" in mirror_visibility_owner
        and ordered(
            mirror_visibility_owner,
            "reflected_sky_ctx.enabled",
            "GL_DrawWorldReflected(",
        ),
        "the reflected sky half must run inside the sky_complete callback right after the reflected skybox",
    )

    # This placement is load-bearing.  A late depth-off GL_EQUAL pass would
    # paint smoke over opaque aliases because aliases update depth, not the SKY
    # stencil.  The hook is outside GPUT_WORLD (queries cannot nest), directly
    # after the world has also finished all celestial overlays, yet before
    # bmodels, Grass, mirrors and opaque aliases can overdraw the early half.
    render_frame = body_of(main_c, "static void GL_DrawSceneContent(")
    check(
        "R_AvfxSurfaceVolumes_DrawSkyPass" not in render_frame
        and forward_world.count("R_AvfxSurfaceVolumes_DrawSkyPass()") == 1
        and ordered(
            render_frame,
            "GL_DrawWorld()",
            "GL_ClassifyEntities()",
            "GL_DrawEntities(glr.ents.bmodels)",
            "R_AvfxGrass_Draw()",
            "GL_DrawEntities(glr.ents.opaque)",
        ),
        "direct sky half must run exactly once inside GL_DrawWorld, before bmodels/Grass/opaque aliases",
    )

    # Exact stencil/depth contract.  SKY is read-only GL_EQUAL without depth;
    # the late direct pass is depth-tested GL_NOTEQUAL only after same-frame
    # early success, else it keeps the old depth-only fallback.  This is the
    # no-wall-bypass guarantee.
    check(
        "s_draw_mode == SV_DRAW_SKY" in raw_draw
        and "qglDisable(GL_DEPTH_TEST)" in raw_draw
        and "qglStencilMask(0x00)" in raw_draw
        and "qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP)" in raw_draw
        and "qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_SKY," in raw_draw
        and "AVFX_STENCIL_BIT_SKY | AVFX_STENCIL_BIT_SHIP" in raw_draw,
        "sky mode must be depth-off, stencil-read-only GL_EQUAL SKY|SHIP",
    )
    check(
        "s_direct_sky_drawframe == glr.drawframe" in raw_draw
        and "qglEnable(GL_DEPTH_TEST)" in raw_draw
        and "qglStencilFunc(GL_NOTEQUAL, AVFX_STENCIL_BIT_SKY," in raw_draw
        and re.search(
            r"if\s*\([^)]*s_direct_sky_drawframe\s*==\s*glr\.drawframe[^)]*\).*?"
            r"qglStencilFunc\s*\(\s*GL_NOTEQUAL",
            raw_draw,
            flags=re.S,
        ) is not None
        and re.search(
            r"else\s*\{?\s*qglDisable\s*\(\s*GL_STENCIL_TEST\s*\)",
            raw_draw,
            flags=re.S,
        ) is not None,
        "late direct pass must use depth+NOTEQUAL only after same-drawframe success, else depth-only fallback",
    )

    # Like the accepted mist split, a cached OR of immutable sky_exit bits arms
    # an all-stream screen partition.  Do not manufacture a per-lobe shader flag
    # or a second visibility stream: SKY/WORLD stencil masks partition pixels.
    check(
        "s_resident_snap.has_sky_exit" in wanted
        and not any(
            token in raw_draw
            for token in ("SV_DRAW_SKY_LOBE_FILTER", "sv_sky_lobe_stream_", "s_sky_index_scratch")
        ),
        "sky split must use cached has_sky_exit and the normal stream, not a new per-lobe stream/variant",
    )

    # Mirror: the early half follows the reflected world SKY stamp and precedes
    # reflected Grass, which must be allowed to occlude it.  The established
    # post-alias seam remains the world half.  A consumed per-capture ticket is
    # required because several mirrors can share one glr.drawframe.
    mirror_plane = body_of(mirror_c, "static void ms_capture_plane_(")
    mirror_world = mirror_plane.find("GL_DrawWorldReflected(")
    mirror_grass = mirror_plane.find("R_AvfxGrass_Draw()")
    mirror_alias = mirror_plane.find("R_AvfxDrawAliasCaptureLayers(")
    dynamic_capture = body_of(
        mirror_c, "void R_AvfxMirrorSurfaces_DrawDynamicCapture(const void *opaque)"
    )
    alias_replay = body_of(mesh_c, "void R_AvfxDrawAliasCaptureLayers(")
    check(
        0 <= mirror_world < mirror_grass < mirror_alias
        and "R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(" not in mirror_plane
        and "R_AvfxSurfaceVolumes_DrawMirrorCapture(" in dynamic_capture
        and ordered(
            alias_replay,
            "q2prox_alias_capture_replay_layers_",
            "R_AvfxMirrorSurfaces_DrawDynamicCapture",
        ),
        "the reflected sky half lives in the sky_complete callback before Grass/aliases; the post-alias callback stays the world half",
    )
    mirror_sky_draw = body_of(
        renderer, "bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass("
    )
    mirror_world_draw = body_of(
        renderer, "void R_AvfxSurfaceVolumes_DrawMirrorCapture("
    )
    check(
        "s_capture_sky_pending = false" in mirror_sky_draw
        and ordered(
            mirror_sky_draw,
            "R_AvfxSurfaceVolumes_Draw()",
            "s_draw_submitted_this_call",
            "s_capture_sky_pending = true",
        )
        and "s_capture_sky_pending" in mirror_world_draw
        and ordered(
            mirror_world_draw,
            "s_capture_sky_pending",
            "s_capture_sky_pending = false",
            "R_AvfxSurfaceVolumes_Draw()",
        ),
        "mirror NOTEQUAL authorization must be a successful per-capture ticket consumed before its world draw",
    )

    upload_stream = body_of(
        renderer,
        "static bool sv_upload_index_stream_(const float *indices, int count,",
    )
    bind_slice = body_of(
        renderer,
        "static bool sv_bind_index_stream_slice_(int lane, int first_instance,",
    )
    set_slice = body_of(
        renderer,
        "static void sv_set_index_stream_slice_bound_(int first_instance)",
    )
    lane_mode = body_of(renderer, "static int sv_stream_lane_for_mode_(void)")
    check(
        all(
            token in upload_stream
            for token in (
                "s_capture_stream_frame != glr.drawframe",
                "s_capture_stream_cursor = 0",
                "count > s_index_cap - s_capture_stream_cursor",
                "first_instance += s_capture_stream_cursor",
                "s_capture_stream_cursor += count",
                "*out_first_instance = first_instance",
            )
        )
        and upload_stream.count("qglBufferSubData(") == 1
        and "qglBufferSubData(" not in bind_slice
        and "sv_bind_index_stream_slice_(" not in upload_stream
        and upload_stream.count(
            "sv_set_index_stream_slice_bound_(first_instance)"
        )
        == 1
        and bind_slice.count(
            "sv_set_index_stream_slice_bound_(first_instance)"
        )
        == 1
        and set_slice.count("qglVertexAttribPointer(") == 1
        and "qglBindBuffer(" not in set_slice
        and "if (sv_draw_is_capture_())" in lane_mode
        and "return SV_STREAM_CAPTURE" in lane_mode
        and "SV_DRAW_CAPTURE_SKY" not in lane_mode
        and "SV_DRAW_CAPTURE_WORLD" not in lane_mode
        and "s_capture_split.first_instance = s_draw_submitted_first_instance"
        in mirror_sky_draw
        and all(
            token in raw_draw
            for token in (
                "sv_stream_slice_valid_(SV_STREAM_CAPTURE",
                "s_capture_split.first_instance",
                "s_draw_preuploaded_first_instance =",
                "sv_bind_index_stream_slice_(s_draw_preuploaded_lane",
            )
        )
        and "s_draw_preuploaded_first_instance = 0" in raw_draw
        and "Q_assert(s_draw_submitted_first_instance == 0)" in sky_draw,
        "capture sky pairs must advance to a fresh arena slice, ticket its exact offset/count, and reuse it bind-only while direct stays at zero",
    )

    # Receiver reflection has a different owner: mesh.c stamps the exact liquid
    # receiver and the Surface Volumes call consumes that one stencil mask.  It
    # must not enter either SKY mode or replace the receiver's stencil function.
    receiver = body_of(
        renderer, "void R_AvfxSurfaceVolumes_DrawReceiverReflection("
    )
    check(
        "s_draw_mode = SV_DRAW_RECEIVER" in receiver
        and receiver.count("R_AvfxSurfaceVolumes_Draw()") == 1
        and "SkyPass" not in receiver
        and "GL_EQUAL" not in receiver
        and "GL_NOTEQUAL" not in receiver,
        "receiver reflections must remain one caller-owned stencil pass, outside the SKY split",
    )

    # Only the four split modes enable the pass-owned SKY stencil.  Reset it on
    # failure/success; ordinary direct/capture/warm and receiver calls avoid the
    # service cost and preserve the caller/default stencil state.
    restore = body_of(
        renderer, "static void sv_state_restore_(bool reset_split_stencil)"
    )
    split_stencil = body_of(
        renderer, "static bool sv_draw_uses_split_stencil_(void)"
    )
    check(
        bool(restore)
        and "if (reset_split_stencil)" in restore
        and "qglStencilMask(0xFF)" in restore
        and "qglDisable(GL_STENCIL_TEST)" in restore
        and "qglDepthMask(GL_TRUE)" in restore
        and "qglDepthFunc(GL_LEQUAL)" in restore
        and "qglEnable(GL_DEPTH_TEST)" in restore
        and all(
            mode in split_stencil
            for mode in (
                "SV_DRAW_SKY",
                "SV_DRAW_WORLD",
                "SV_DRAW_CAPTURE_SKY",
                "SV_DRAW_CAPTURE_WORLD",
            )
        )
        and raw_draw.count(
            "sv_state_restore_(sv_draw_uses_split_stencil_())"
        )
        == 2,
        "only split SKY/WORLD paths may reset their stencil; ordinary and receiver paths preserve it",
    )

    # Reuse the one existing shader/program binary.  A sky permutation would
    # revive EGL/WGL compilation stalls for a state-only partition.
    check(
        renderer.count("static const char sv_pass_vs[]") == 1
        and renderer.count("static const char sv_pass_fs[]") == 1
        and "sv_pass_sky_vs" not in renderer
        and "sv_pass_sky_fs" not in renderer
        and '"avfx_surface_volumes_sky"' not in renderer
        and not any(
            token in sky_draw + mirror_sky_draw
            for token in (
                "GL_CompileShader",
                "GL_ShaderBinaryLoad",
                "GL_ShaderBinarySave",
                "qglCreateProgram",
            )
        ),
        "sky halves must reuse the existing shader/program binary; no new source or variant",
    )

    print(
        "AVFX Surface Volumes sky contract: %d checks, %d failure(s)"
        % (checks, len(failures))
    )
    for failure in failures:
        print("  - " + failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
