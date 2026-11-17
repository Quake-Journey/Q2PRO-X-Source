#!/usr/bin/env python3
"""Q2PRO-X AVFX scene reflection snapshot ORDER contract (PO SSR-MOVERS-1
2026-09-05 supersedes the old 2026-08-29 mover exclusion).

Required live order: world < inline BSP < paired colour/depth/VP capture < alias
models < alpha water < Contact. Historical filename retained for callers.
The executable content regression is check_avfx_mover_snapshot.py.

Historical contract (superseded where it excludes architectural movers):
Codex directive
2026-08-29, PCE-1 Bugs/5 "stationary moving BSP content").

The shared rain / Contact SSR source is the world-static colour + packed-depth
snapshot taken by R_AvfxCaptureReflectIfNeeded().  Inline BSP entities
(glr.ents.bmodels: func_rotating, doors, plats, lifts) are DYNAMIC and must not
be inside it.  This guard parses the REAL GL_DrawSceneContent body of
src/refresh/main.c (comments stripped) and proves the frame order

    GL_DrawWorld()
      < R_AvfxCaptureReflectIfNeeded()   (exactly one live call statement)
      < GL_DrawEntities(glr.ents.bmodels)
      < GL_DrawEntities(glr.ents.opaque) / alpha faces / Contact surface pass

plus that the capture copies colour AND packed depth as a pair and records the
current VP (m_avfx_reflect_vp = m_vp) at that same point, and that the runtime
counter of bmodels drawn before a wanted capture exists (GL_DrawEntities) and is
reset per frame (R_RenderFrame).

  python tools/check_avfx_static_snapshot_order_contract.py            # contract
  python tools/check_avfx_static_snapshot_order_contract.py --self-test  # RED-capability

--self-test applies controlled mutations to an IN-MEMORY copy of main.c (the
capture moved back below the bmodel draw; a comment-only call above the bmodel
draw with the live call below; a dead duplicate call; the counter removed) and
requires each to turn the contract RED.  No production file is modified.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "src" / "refresh" / "main.c"


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), text, flags=re.S)
    text = re.sub(r"//[^\n]*", lambda m: " " * len(m.group(0)), text)
    return text


def function_body(text, signature_regex):
    m = re.search(signature_regex, text)
    if not m:
        return None
    i = text.find("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    return None


def live_statement_positions(body, statement):
    """Positions of `statement` as a live statement: not commented (already
    stripped), not inside `if (0)` / `if (false)` / `#if 0`."""
    out = []
    for m in re.finditer(re.escape(statement), body):
        pre = body[:m.start()]
        tail = pre[-200:]
        if re.search(r"if\s*\(\s*(0|false)\s*\)\s*$", tail.rstrip()):
            continue
        if re.search(r"#\s*if\s+0[^\n]*\n(?:(?!#\s*endif).)*$", pre[-2000:], re.S):
            continue
        out.append(m.start())
    return out


def check(text):
    errors = []
    src = strip_comments(text)
    body = function_body(src, r"\bstatic\s+void\s+GL_DrawSceneContent\s*\(\s*void\s*\)")
    if body is None:
        return ["GL_DrawSceneContent body not found"]

    def one(stmt, what):
        pos = live_statement_positions(body, stmt)
        if len(pos) != 1:
            errors.append(f"{what}: expected exactly one live statement `{stmt}` in GL_DrawSceneContent, found {len(pos)}")
            return None
        return pos[0]

    p_world = one("GL_DrawWorld();", "world draw")
    p_capture = one("R_AvfxCaptureReflectIfNeeded();", "world-static capture")
    p_bmodels = one("GL_DrawEntities(glr.ents.bmodels);", "inline BSP entity draw")
    p_opaque = one("GL_DrawEntities(glr.ents.opaque);", "opaque alias draw")
    p_alpha = one("GL_DrawAlphaFaces();", "alpha faces")
    p_contact = one("R_DrawAvfxContactSurfacePass(false);", "Contact late surface pass")
    p_submerged = one("R_DrawAvfxContactSurfacePass(true);", "Contact submerged surface pass")
    if None not in (p_opaque, p_submerged, p_alpha):
        if not (p_opaque < p_submerged < p_alpha):
            errors.append("submerged Contact must blend into opaque receivers BEFORE alpha water")
    if None not in (p_world, p_capture, p_bmodels, p_opaque, p_alpha, p_contact):
        if not (p_world < p_capture):
            errors.append("the world-static capture must run AFTER GL_DrawWorld()")
        if not (p_world < p_bmodels < p_capture < p_opaque):
            errors.append("scene capture must include inline BSP after world, but exclude alias models")
        if not (p_bmodels < p_opaque < p_alpha < p_contact):
            errors.append("forward render order (bmodels < opaque alias < alpha faces < Contact surface) is broken")
        # Only inline BSP entities may precede the capture.
        for m in re.finditer(r"GL_DrawEntities\s*\(", body):
            if m.start() < p_capture and m.start() != p_bmodels:
                errors.append("a non-BSP entity draw precedes the scene capture")
                break

    # the capture body: colour + packed depth as a pair, and the VP at that point
    cap = function_body(src, r"\bvoid\s+R_AvfxCaptureReflectIfNeeded\s*\(\s*void\s*\)")
    if cap is None:
        errors.append("R_AvfxCaptureReflectIfNeeded body not found")
    else:
        blits = re.findall(r"qglBlitFramebuffer\s*\(", cap)
        if len(blits) < 2:
            errors.append("the capture must blit colour AND packed depth (two glBlitFramebuffer calls)")
        if "FBO_REFLECT_COLOR" not in cap or "FBO_REFLECT_DEPTH" not in cap:
            errors.append("the capture must target FBO_REFLECT_COLOR and FBO_REFLECT_DEPTH")
        if not re.search(r"memcpy\s*\(\s*gls\.u_block\.m_avfx_reflect_vp\s*,\s*gls\.u_block\.m_vp", cap):
            errors.append("the capture must record the current VP (m_avfx_reflect_vp = m_vp) at the capture point")
        if "avfx_reflect_captured_this_frame = true" not in cap:
            errors.append("the capture must mark avfx_reflect_captured_this_frame")

    # the objective counter: bmodels drawn before a wanted capture (must exist, reset per frame)
    ents = function_body(src, r"\bstatic\s+void\s+GL_DrawEntities\s*\(\s*entity_t\s*\*\s*ent\s*\)")
    if ents is None:
        errors.append("GL_DrawEntities body not found")
    else:
        bm = ents.find("GL_DrawBspModel(")
        if bm < 0:
            errors.append("GL_DrawEntities: inline BSP model draw not found")
        elif "avfx_bmodels_before_capture++" not in ents[:bm] \
                or "!glr.avfx_reflect_captured_this_frame" not in ents[:bm]:
            errors.append("GL_DrawEntities: the bmodel-before-capture counter must be incremented before GL_DrawBspModel "
                          "when the capture has not run yet")
    rf = function_body(src, r"\bvoid\s+R_RenderFrame\s*\(\s*const\s+refdef_t\s*\*\s*fd\s*\)")
    if rf is None:
        errors.append("R_RenderFrame body not found")
    else:
        if "avfx_reflect_captured_this_frame = false" not in rf or "avfx_bmodels_before_capture = 0" not in rf:
            errors.append("R_RenderFrame must reset the per-frame capture flag and bmodel counter")
    return errors


MUTATIONS = [
    ("capture moved before the bmodel draw",
     lambda t: move_capture_below_bmodels(t)),
    ("comment-only capture after the bmodel draw, live call before",
     lambda t: move_capture_below_bmodels(t).replace(
         "    GL_ClassifyEntities();\n",
         "    /* R_AvfxCaptureReflectIfNeeded(); */\n    GL_ClassifyEntities();\n", 1)),
    ("dead duplicate capture after the bmodel draw (if (0)), live call before",
     lambda t: move_capture_below_bmodels(t).replace(
         "    GL_ClassifyEntities();\n",
         "    if (0) R_AvfxCaptureReflectIfNeeded();\n    GL_ClassifyEntities();\n", 1)),
    ("bmodel-before-capture counter removed",
     lambda t: t.replace("glr.avfx_bmodels_before_capture++;", "", 1)),
    ("VP no longer recorded at the capture point",
     lambda t: re.sub(r"memcpy\s*\(\s*gls\.u_block\.m_avfx_reflect_vp\s*,\s*gls\.u_block\.m_vp",
                      "memcpy(gls.u_block.m_avfx_reflect_vp, s_avfx_reflect_snapshot_vp", t, count=1)),
]


def move_capture_below_bmodels(t):
    """Mutation helper: relocate the live capture statement (with its guard line)
    to just before the bmodel draw (historical helper name retained)."""
    call = "            R_AvfxCaptureReflectIfNeeded();\n"
    guard = "        if (!(glr.fd.rdflags & RDF_NOWORLDMODEL))   /* not for menu model previews - see note above */\n"
    if guard + call not in t:
        return t
    t = t.replace(guard + call, "", 1)
    return t.replace("    GL_DrawEntities(glr.ents.bmodels);\n",
                     guard + call + "    GL_DrawEntities(glr.ents.bmodels);\n", 1)


def main(argv):
    text = MAIN.read_text(encoding="utf-8")
    if "--self-test" in argv:
        bad = 0
        for name, fn in MUTATIONS:
            mutated = fn(text)
            if mutated == text:
                print(f"[static-snapshot-order] self-test '{name}': mutation anchor missing")
                bad += 1
                continue
            errs = check(mutated)
            verdict = "RED" if errs else "GREEN"
            print(f"[static-snapshot-order] self-test '{name}': mutated contract {verdict}")
            if not errs:
                bad += 1
        print(f"[static-snapshot-order] self-test: {'GREEN' if not bad else 'RED'} ({bad} non-red-capable)")
        return 1 if bad else 0
    errors = check(text)
    if errors:
        print("AVFX static snapshot order contract: RED")
        for e in errors:
            print("  - " + e)
        return 1
    print("AVFX scene snapshot order contract: GREEN (world < bmodels < capture < opaque < alpha < Contact; "
          "colour+depth pair + VP at the capture point; bmodel-before-capture counter present and reset per frame)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
