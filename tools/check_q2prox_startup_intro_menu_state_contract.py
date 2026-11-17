#!/usr/bin/env python3
"""Guard the raw-GL startup Intro pass against dropping queued 2D UI.

The engine's 2D renderer batches menu geometry and caches state bits.  A private
program may only be built after that batch is flushed, and every private draw
must leave a real engine 2D program bound.  Otherwise the cached state can say
"UI shader active" while GL_CURRENT_PROGRAM is zero, producing a black menu
with only the private fireworks pass visible.
"""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
DRAW = ROOT / "src/refresh/draw.c"
MENU = ROOT / "src/client/ui/menu.c"
SCREEN = ROOT / "src/client/screen.c"


def function_body(source: str, signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"missing {signature}")
    brace = source.find("{", start)
    if brace < 0:
        raise AssertionError(f"missing body for {signature}")
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1:index]
    raise AssertionError(f"unterminated body for {signature}")



HELPERS = (
    "startup_intro_menu_enter_",
    "startup_intro_menu_bind_",
    "startup_intro_menu_leave_",
)


def effective_body(source: str, signature: str) -> str:
    """The function body with the shared GL-discipline helpers inlined.

    The save/flush/bind/restore sequence is shared by every private pass, so a
    pass proves the contract by CALLING it, not by repeating it.  Inlining here
    keeps every assertion below meaningful while letting the code stay in one
    place."""
    body = function_body(source, signature)
    bodies = {name: function_body(source, name + "(") for name in HELPERS}
    out = []
    for line in body.split(chr(10)):
        hit = None
        for name in HELPERS:
            if name + "(" in line:
                hit = name
                break
        out.append(bodies[hit] if hit else line)
    return chr(10).join(out)


def check_private_pass(source: str, signature: str, label: str,
                       errors: list) -> None:
    body = effective_body(source, signature)

    flush = body.find("GL_Flush2D();")
    build = body.find("startup_intro_menu_build_()")
    state = body.find("GL_StateBits(", max(build, 0))
    private = body.find("qglUseProgram(s_startup_intro_menu.program)")
    draw = body.find("qglDrawArrays(GL_TRIANGLES, 0, 3)")
    zero = body.rfind("qglUseProgram(0)")
    restore_2d = body.rfind("GL_Setup2D();")
    rebind = body.find("GL_StateBits(", max(restore_2d, 0))

    if min(flush, build) < 0 or not flush < build:
        errors.append(
            f"{label}: queued menu geometry is not flushed before the build"
        )
    if min(build, state, private, draw) < 0 or not build < state < private < draw:
        errors.append(
            f"{label}: must force engine state before binding the private program"
        )

    pre_state = body[build:state] if build >= 0 and state >= 0 else ""
    if not re.search(r"gls\.state_bits\s*=\s*\~\s*\(glStateBits_t\)0|GL_InvalidateStateBits\(\)", pre_state):
        errors.append(
            f"{label}: state bits are not invalidated before the private pass"
        )

    if min(zero, restore_2d, rebind) < 0 or not zero < restore_2d < rebind:
        errors.append(
            f"{label}: does not rebind a real engine 2D program before returning"
        )

    if "GL_RestoreEngineVertexArrays();" not in body[draw:]:
        errors.append(f"{label}: private VAO is not restored to the engine VAO")

    # UI_Draw can legitimately leave its clip active.  The foreground
    # fullscreen bloom/glint must suspend that driver scissor, not silently
    # return and erase all external logo electricity.  Preserve the exact box
    # so subsequent UI/HUD drawing observes the state it owned before us.
    before_flush = body[:flush] if flush >= 0 else body
    if re.search(r"\|\|\s*draw\.scissor", before_flush):
        errors.append(f"{label}: active UI scissor still rejects foreground stages")
    # The exact driver box is saved, clipping is suspended for the pass, and
    # the box is put back verbatim.  The names live in the shared helpers now,
    # which is why the body is read with the helpers inlined.
    for token in ("sv->scissor = draw.scissor;",
                  "qglGetIntegerv(GL_SCISSOR_BOX, sv->scissor_box);",
                  "qglDisable(GL_SCISSOR_TEST);",
                  "qglEnable(GL_SCISSOR_TEST);",
                  "qglScissor(sv->scissor_box[0]"):
        if token not in body:
            errors.append(f"{label}: does not preserve UI scissor: {token}")

    # GL_RestoreEngineVertexArrays() physically disables all vertex attributes
    # and leaves the cache at GLA_NONE.  Poisoning array_bits with ~0 after that
    # makes the following 2D batch believe its position/UV/colour attributes
    # are already enabled, so the complete menu silently draws from constant
    # attributes (the black-screen regression reproduced by screenshotjpg).
    restore_arrays = body.find("GL_RestoreEngineVertexArrays();", max(draw, 0))
    restore_tail = body[restore_arrays:restore_2d] \
        if min(restore_arrays, restore_2d) >= 0 else ""
    if re.search(r"gls\.array_bits\s*=\s*~", restore_tail):
        errors.append(
            f"{label}: vertex-array restore is followed by a poisoned ~0 cache"
        )

    # A private program samples the logo through raw GL ownership.  Returning
    # with engine texture/buffer caches still trusted can make later white-pic
    # fills work while logo/font atlas batches sample a stale binding.  The
    # raw-pass boundary must force ordinary UI to bind its resources again.
    post_draw = body[draw:]
    if not re.search(r"gls\.texnums\s*\[.*?\]\s*=\s*~", post_draw, re.S):
        errors.append(f"{label}: does not invalidate engine texture bindings")
    if "gls.u_block_dirty = true;" not in post_draw:
        errors.append(f"{label}: does not force a fresh engine 2D uniform upload")



def main() -> int:
    source = DRAW.read_text(encoding="utf-8")
    menu_source = MENU.read_text(encoding="utf-8")
    logo_body = function_body(menu_source, "static void MenuModern_DrawMainLogo(")
    modern_body = function_body(menu_source, "static void Menu_DrawModern(")
    screen_source = SCREEN.read_text(encoding="utf-8")
    errors: list = []

    # EVERY private pass, not just the first one written.
    check_private_pass(source, "void R_DrawStartupIntroMenuEffect(",
                       "logo compositor", errors)
    check_private_pass(source, "void R_DrawStartupIntroTextEcho(",
                       "text echo", errors)

    if re.search(r"\ba\s*\*=", logo_body):
        errors.append(
            "Intro attenuates the baseline menu logo instead of adding bloom/glint around it"
        )

    # Raw GL must not split the normal menu batch.  Background presentation is
    # flushed before UI_Draw; logo-only foreground presentation is flushed
    # after it.  This makes the accepted menu one indivisible interactive draw
    # on both WGL and EGL.
    if "R_DrawStartupIntroMenuEffect(" in modern_body or \
            "R_DrawStartupIntroMenuEffect(" in logo_body:
        errors.append("private Intro GL still interleaves the ordinary menu batch")

    bg = screen_source.find("UI_DrawStartupIntroPresentation(false);")
    ui = screen_source.find("UI_Draw(cls.realtime);", max(bg, 0))
    fg = screen_source.find("UI_DrawStartupIntroPresentation(true);", max(ui, 0))
    if min(bg, ui, fg) < 0 or not bg < ui < fg:
        errors.append(
            "screen compositor order is not Intro-background < complete UI < logo foreground"
        )

    presentation = function_body(
        menu_source, "void UI_DrawStartupIntroPresentation(bool foreground)"
    ) if "void UI_DrawStartupIntroPresentation(bool foreground)" in menu_source else ""
    for token in ("KEY_MENU", "MenuModern_IsMainMenu", "UI_MenuModernVisualEnabled",
                  "Menu_GetDisplayedLogoState", "MenuModern_EnsureLogo"):
        if token not in presentation:
            errors.append(f"top-level Intro presentation eligibility missing {token}")
    effect_state = function_body(
        menu_source, "static bool MenuModern_GetLogoEffectState("
    ) if "static bool MenuModern_GetLogoEffectState(" in menu_source else ""
    if "CL_StartupIntro_GetPresentation" not in effect_state:
        errors.append("shared Intro/persistent state no longer consults the real Intro authority")
    preview = function_body(menu_source, "static void Menu_DrawLogoPreview(")
    if "R_DrawStartupIntroMenuEffect(" in preview:
        errors.append("settings preview interleaves raw compositor with menu rows")
    display_state = function_body(menu_source, "static bool Menu_GetDisplayedLogoState(")
    if "MenuModern_GetLogoEffectState" not in display_state:
        errors.append("settings preview no longer shares the main logo clock/state")

    if errors:
        print("Q2PRO-X startup Intro menu GL state contract: RED")
        for error in errors:
            print(f"ERROR: {error}")
        return 1

    print(
        "Q2PRO-X startup Intro menu GL state contract: OK "
        "(flush-before-build, forced private state, physical 2D program/VAO restore)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
