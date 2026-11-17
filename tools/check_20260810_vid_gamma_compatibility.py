#!/usr/bin/env python3
"""Guard legacy vid_gamma semantics after the sparkq2 1.5 regression.

Existing configs must keep the pre-2026-07-27 texture-domain meaning of
``vid_gamma``.  A separate neutral-by-default ``vid_display_gamma`` owns the
optional live final-composite curve; no persisted legacy value may silently
be promoted to a whole-frame transform.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8", errors="ignore")


def function_body(text: str, signature: str) -> str:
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
                return text[brace + 1:pos]
    return ""


TEX = read("src/refresh/texture.c")
MAIN = read("src/refresh/main.c")
SHADER = read("src/refresh/shader.c")
GL_H = read("src/refresh/gl.h")
OWNERSHIP = read("src/common/q2prox_config_ownership.c")
CVINFO = read("src/client/q2prox_cvar_info_q2pro.c")
MENUS = [
    read("src/client/ui/q2pro-x.menu2"),
    read("src/client/ui/q2pro-x-mp.menu2"),
]


def main() -> int:
    failures: list[str] = []

    def need(condition: bool, message: str) -> None:
        print(("GREEN: " if condition else "RED: ") + message)
        if not condition:
            failures.append(message)

    scale = function_body(TEX, "static void GL_LightScaleTexture(")
    init = function_body(TEX, "void GL_InitImages(void)")
    display_active = function_body(TEX, "bool GL_DisplayGammaActive(void)")

    need("gl_static.use_shaders && (type == IT_WALL || type == IT_SKIN)" not in scale,
         "programmable WGL/EGL keeps legacy wall/skin vid_gamma upload semantics")
    need('Cvar_Get("vid_gamma", "1", CVAR_ARCHIVE)' in init
         and "if (r_config.flags & QVF_GAMMARAMP)" in init
         and "if ((r_config.flags & QVF_GAMMARAMP) || gl_static.use_shaders)" not in init
         and "gl_gamma->flags |= CVAR_FILES" in init,
         "legacy vid_gamma remains saved and texture-reload latched without hardware gamma")

    need('Cvar_Get("vid_display_gamma", "1", CVAR_ARCHIVE)' in init,
         "new final-composite gamma is explicit and neutral by default")
    need(bool(display_active) and "gl_display_gamma" in display_active
         and "gl_gamma" not in display_active
         and "QVF_GAMMARAMP" not in display_active,
         "display gamma is live, independent, and never inherits vid_gamma or hwgamma state")
    need("GL_DisplayGammaActive" in MAIN
         and "GL_DisplayGammaValue" in SHADER
         and "GL_SoftwareGamma" not in MAIN + SHADER + GL_H,
         "the final-composite path consumes only the explicit display-gamma contract")

    video_owner = OWNERSHIP[OWNERSHIP.find('"vid_driver"'):
                            OWNERSHIP.find('/* renderer preferences */')]
    need(all(name in video_owner for name in
             ('"vid_driver"', '"vid_gamma"', '"vid_display_gamma"'))
         and video_owner.find('"vid_gamma"') < video_owner.find('"vid_display_gamma"'),
         "global video preferences own vid_display_gamma beside legacy vid_gamma")
    need('{ "vid_display_gamma"' in CVINFO
         and "final-composite" in CVINFO
         and "Apply the legacy `vid_gamma` curve as a hardware gamma ramp" in CVINFO,
         "cvar help documents the split instead of reinterpreting old configs")

    for menu, label in zip(MENUS, ("SP", "MP")):
        legacy_rows = [line for line in menu.splitlines()
                       if re.search(r'\bvid_gamma\s+0\.3\s+3\s+0\.05\s*$', line)]
        display_rows = [line for line in menu.splitlines()
                        if re.search(r'\bvid_display_gamma\s+0\.3\s+3\s+0\.05\s*$', line)]
        need(len(legacy_rows) == 2
             and all("--live" not in line and "texture" in line.lower()
                     for line in legacy_rows),
             f"{label} menus present legacy vid_gamma as texture-domain and reload-latched")
        need(len(display_rows) == 2
             and all("--live" in line and "final-composite" in line.lower()
                     for line in display_rows),
             f"{label} menus expose explicit live final-composite gamma")

    print("---")
    if failures:
        print(f"sparkq2 vid_gamma compatibility: FAIL ({len(failures)})")
        return 1
    print("sparkq2 vid_gamma compatibility: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
