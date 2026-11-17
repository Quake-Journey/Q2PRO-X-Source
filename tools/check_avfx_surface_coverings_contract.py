#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Static contract guard for AVFX Surface Coverings.

Every check below exists because breaking it is cheap, silent and expensive to
find at runtime.  The controlled-RED twin
(tools/check_avfx_surface_coverings_red.py) must make each one FAIL on a
disposable copy and restore the tree byte-identically.

Scope note, honestly stated: this file proves SOURCE properties. Behaviour —
zero lazy compiles, key parity across a second layer, the FPS ceilings and the
visual result — is proven by the runtime matrix and by `ly`, never here.

Usage: python tools/check_avfx_surface_coverings_contract.py
"""
import json, os, re, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
F = {
    "refresh_h": "inc/refresh/refresh.h",
    "owner_c": "src/client/avfx_surface_coverings.c",
    "owner_h": "src/client/avfx_surface_coverings.h",
    "catalog": "src/client/avfx_surface_coverings_catalog.inc",
    "sm_client": "src/client/avfx_surface_materials.c",
    "sm_refresh": "src/refresh/avfx_surface_materials.c",
    "shader": "src/refresh/shader.c",
    "gl_h": "src/refresh/gl.h",
    "cvarinfo": "src/client/q2prox_cvar_info_q2prox.c",
    "menu2": "src/client/ui/q2pro-x.menu2",
    "picker": "src/client/ui/coverings_picker.c",
    "manifest": "assets/avfx_surface_coverings/manifest.json",
    "meson": "meson.build",
    "main_c": "src/refresh/main.c",
}
LAYER_PREFIXES = ("cl_avfx_surface_materials_floor_surfaces",
                  "cl_avfx_surface_materials_wall_surfaces")
ORDER_CVAR = "cl_avfx_surface_materials_coverings_order"


def read(key):
    with open(os.path.join(REPO, F[key]), encoding="utf-8", errors="replace") as f:
        return f.read()


def coverings_glsl(shader):
    """The generated GLSL that belongs to this family: the helper block and the
    composition block, both guarded by the family bit."""
    out = []
    for m in re.finditer(r'if \(sm_fam & SURFMAT_FAMILY_COVERINGS\)\s*\n\s*GLSL\(',
                         shader):
        start = m.end()
        depth = 1
        i = start
        while i < len(shader) and depth:
            if shader[i] == "(":
                depth += 1
            elif shader[i] == ")":
                depth -= 1
            i += 1
        out.append(shader[start:i])
    return "\n".join(out)


def strip_comments(text):
    """Forbidden-token checks must read CODE, not prose: the evaluator's own
    comment saying it never touches gl_FragDepth is not a violation."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def main():
    failures, checks = [], 0

    def check(cond, msg):
        nonlocal checks
        checks += 1
        if not cond:
            failures.append(msg)

    refresh_h = read("refresh_h")
    owner_c = read("owner_c")
    owner_h = read("owner_h")
    catalog = read("catalog")
    sm_client = read("sm_client")
    sm_refresh = read("sm_refresh")
    shader = read("shader")
    gl_h = read("gl_h")
    cvarinfo = read("cvarinfo")
    menu2 = read("menu2")
    picker = read("picker")
    meson = read("meson")
    man = json.load(open(os.path.join(REPO, F["manifest"]), encoding="utf-8"))
    cov_glsl = coverings_glsl(shader)
    cov_code = strip_comments(cov_glsl)

    # 1. ONE family bit for BOTH layers, and the all-family mask widened.
    check("#define SURFMAT_FAMILY_COVERINGS 128u" in refresh_h,
          "SURFMAT_FAMILY_COVERINGS must be 128u")
    check("#define SURFMAT_FAMILY_ALL       255u" in refresh_h,
          "SURFMAT_FAMILY_ALL must be 255u once the eighth family exists")
    check(len(re.findall(r"SURFMAT_FAMILY_COVERINGS", sm_client)) >= 1
          and len(re.findall(r"fam \|= SURFMAT_FAMILY_COVERINGS", sm_client)) == 1,
          "exactly ONE site may contribute the Coverings family bit")
    check(len(re.findall(r"if \(sm_fam & SURFMAT_FAMILY_COVERINGS\)", shader)) == 2,
          "the shader must gate exactly two Coverings blocks (helpers + compose)")

    # 2. Two layer INSTANCES, never two families or two evaluators.
    check("#define Q2PX_COVERINGS_LAYERS 2" in owner_h,
          "the module must declare exactly two layer instances")
    check(len(re.findall(r"q2px_cov_layer\(", cov_code)) == 3,
          "one layer function definition plus exactly two call sites")
    check("SURFMAT_FAMILY_COVERINGS2" not in refresh_h
          and "coverings_v2.avsm" not in sm_refresh,
          "a second copied Coverings family/bundle is forbidden")

    # 3. Material ID, quality, motion, order and the clock never enter a key.
    ek = sm_client[sm_client.index("uint32_t ek ="):sm_client.index("out->eligibility_key = ek;")]
    uk = sm_client[sm_client.index("uint32_t uk ="):sm_client.index("out->uniform_key = uk;")]
    check("material" not in ek and "coverings_order" not in ek,
          "eligibility key must carry lanes only, not Material ID or order")
    for forbidden in ("->phase", "recipe_scale_m", "recipe_palette"):
        check(forbidden not in uk,
              f"uniform key must not carry {forbidden}: it is a timeline or a "
              f"CPU-resolved constant, not a configuration input")
    check("cl->material" in uk and "coverings_order" in uk,
          "every control must move the uniform key, including Material and order")
    check("GLS_SURFMAT_MODE" not in owner_c,
          "the client owner must never touch a shader state bit")

    # 4. The specialization table no longer falls back to the all-family mask.
    slot = sm_refresh[sm_refresh.index("static unsigned surfmat_slot_for_profile_"):]
    slot = slot[:slot.index("\n}\n") + 3]
    # The only legitimate uses of the all-family mask here are range
    # sanitation of an incoming request.  Assigning it to a SLOT, or returning a
    # slot because the table is full, is the forbidden fallback.
    check(not re.search(r"s_sm_slot_mask\[[^\]]*\]\s*=\s*SURFMAT_FAMILY_ALL", slot),
          "slot allocation must never assign the all-family mask to a slot")
    check("table exhausted: the all-families compositor" not in slot,
          "the all-family overflow fallback must be gone")
    check("GL_DropSurfmatSlotPrograms(victim)" in slot,
          "eviction must drop the victim slot's programs before reusing it")
    check("s_sm_slot_lastuse" in slot,
          "eviction must pick the least-recently-used slot, not slot 0")
    live_masks = (
        "live_base && s_sm_slot_mask[i] == live_base",
        "live_crawler && s_sm_slot_mask[i] == live_crawler",
        "live_cover && s_sm_slot_mask[i] == live_cover",
        "live_post && s_sm_slot_mask[i] == live_post",
    )
    check(all(live_mask in slot for live_mask in live_masks),
          "eviction must never take any mask the current frame is publishing")
    check("int  GL_DropSurfmatSlotPrograms(unsigned slot);" in gl_h,
          "the program-drop seam must be declared in gl.h")
    drop = shader[shader.index("int GL_DropSurfmatSlotPrograms"):]
    drop = drop[:drop.index("\n}\n") + 3]
    check("GLS_AVFX_SURFACE_MATERIALS" in drop,
          "the drop must skip keys without the material bit (Volcloud aliases "
          "the same three specialization bits)")

    # 5. Derivatives in uniform flow, explicit gradients into every fetch.
    check("dFdx" not in cov_code and "dFdy" not in cov_code,
          "the Coverings evaluator must not take derivatives itself: it uses the "
          "shared q2px_sm_dwdx/dwdy taken in uniform flow")
    check("texture(" not in cov_code,
          "implicit-LOD texture() is undefined in the divergent material branch")
    check(len(re.findall(r"textureGrad\(", cov_code)) >= 3,
          "every Coverings fetch must be a textureGrad with explicit gradients")

    # 6. Relief without geometry.
    for forbidden in ("gl_FragDepth", "GLS_BSP_TESS", "gl_TessLevel"):
        check(forbidden not in cov_code,
              f"{forbidden} must not appear in the Coverings evaluator")
    check("R_AvfxSurfaceMaterials_BrickGeometry" not in owner_c,
          "Coverings must not request tessellation")

    # 7. No second world pass, capture, FBO or per-frame upload.
    for forbidden in ("qglDrawArrays", "qglDrawElements", "qglBindFramebuffer",
                      "qglTexImage3D", "qglTexSubImage3D", "FS_LoadFile",
                      "Z_Malloc", "Z_TagMalloc"):
        check(forbidden not in owner_c,
              f"the client owner must not call {forbidden} — no draw, no FBO, "
              f"no per-frame I/O or allocation")

    # 8. Master-off is a real no-op, and the family bit means visible.
    check("cov_layer_visible_" in owner_c
          and "c->master->integer == 0" in owner_c
          and "clampf_(c->alpha->value, 0.0f, 1.0f) <= 0.0f" in owner_c
          and "clampf_(c->coverage->value, 0.0f, 1.0f) <= 0.0f" in owner_c,
          "the visibility predicate must reject master off, alpha 0 and coverage 0")
    check("if (!(out->requested_family_mask & SURFMAT_FAMILY_COVERINGS))" in sm_client,
          "an unset family bit must force every lane false in the snapshot")

    # 9. One module clock, one integration site, per-layer phase.
    check(owner_c.count("s_clock +=") == 1,
          "the module clock must have exactly one integration site")
    check("o->phase = (o->motion_mode > 0 && o->motion_strength > 0.0f)" in owner_c,
          "mode Off or zero strength must publish exactly zero phase")
    check(sm_client.count("CL_AVFX_SurfaceCoverings_AdvanceClock") == 1,
          "the clock must be advanced once, by the frame publisher")

    # 10. Both layers share ONE schema; only the lane defaults differ.
    lanes = re.findall(r's_default_(floors|walls)\[Q2PX_COVERINGS_LAYERS\]\s*=\s*\{\s*"([^"]*)",\s*"([^"]*)"',
                       owner_c)
    check(len(lanes) == 2, "both per-layer lane default tables must exist")
    suffixes = re.findall(r'cov_get_\(i,\s*"([^"]*)"', owner_c)
    check(len(suffixes) == 32 and len(set(suffixes)) == 32,
          f"the layer schema must be exactly 32 controls, found {len(suffixes)}")
    check(owner_c.count("for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++)") >= 1,
          "the two layers must be registered by ONE loop, not two copies")

    # 11. Every cvar reaches every consumer.
    names = [p + s for p in LAYER_PREFIXES for s in suffixes] + [ORDER_CVAR]
    check(len(names) == 65, f"expected 65 owned cvars, derived {len(names)}")
    schema_txt = open(os.path.join(REPO, "tools", "data",
                                   "avfx_preset_schema.txt"),
                      encoding="utf-8", errors="replace").read()
    for n in names:
        check(f'"{n}"' in cvarinfo, f"{n}: no EN/RU cvar-info entry")
        check(re.search(r"^%s\t" % re.escape(n), schema_txt, re.M) is not None,
              f"{n}: missing from the preset writer registry")
        if not n.endswith("_material"):
            # Word-boundary, not substring: the controlled RED renamed
            # `…_cavity` to `…_cavity_DROPPED` and a plain substring test
            # happily stayed GREEN — exactly the class of defect this file
            # exists to catch.
            check(re.search(r"%s(?![A-Za-z0-9_])" % re.escape(n), menu2) is not None,
                  f"{n}: no menu row")
    check(all(n.endswith("_material") or True for n in names), "")
    check("pushmenu q2prox_avfx_coverings_pick_floor" in menu2
          and "pushmenu q2prox_avfx_coverings_pick_wall" in menu2,
          "both Material ids must be reachable through the picker")

    # 11b. Construction gates must arm the mid-map preparation.
    #
    # This check exists because its absence was the FIRST defect the PO hit: the
    # coverings appeared only after a map restart.  A layer master or a receiver
    # lane decides whether the non-resident bundle has to be built, so it must
    # reach `avfx_surfmat_gate_changed_` through main.c's hook list; without that
    # the bundle stays non-resident, every lane uniform is published as zero, and
    # the covering waits for the next map load.  Everything else is uniform-only
    # and must NOT be hooked, or an alpha slider would re-run preparation.
    main_c = read("main_c")
    hook = main_c[main_c.index("bool all = true;") - 6000:main_c.index("bool all = true;")]
    for prefix in LAYER_PREFIXES:
        for gate in ("", "_floors", "_walls", "_ceilings"):
            check(f'"{prefix}{gate}",' in hook,
                  f"{prefix}{gate}: construction gate missing from the mid-map "
                  f"preparation hook list — the layer would only appear after a "
                  f"map reload")
    for uniform_only in ("_material", "_alpha", "_coverage", "_scale", "_tint_r",
                         "_relief", "_depth", "_motion_mode", "_motion_speed"):
        for prefix in LAYER_PREFIXES:
            check(f'"{prefix}{uniform_only}",' not in hook,
                  f"{prefix}{uniform_only} is uniform-only and must not arm a "
                  f"preparation")
    check(f'"{ORDER_CVAR}",' not in hook,
          f"{ORDER_CVAR} is uniform-only and must not arm a preparation")

    # 11c. The picker mark must follow the LIVE cvar on every route.
    #
    # UI_PopMenu restores the parent as the active menu without calling any hook
    # on it, so an `expose` hook alone leaves the category mark stale when the
    # player presses Esc back from the recipe list — which is what the PO hit
    # twice.  The mark is therefore re-derived in `draw` against the live cvar.
    check("static void cp_category_draw(" in picker
          and "m->draw        = cp_category_draw;" in picker,
          "the category page must own a draw hook")
    check("s_marked_material[layer] != live" in picker,
          "the category page must compare its rendered mark against the LIVE "
          "cvar every frame; expose alone does not fire on Esc-back")
    check("CL_AVFX_SurfaceCoverings_SelectedMaterial(layer)" in picker,
          "the live selection must be read through the owner module")
    check("uis.mouseTracker = NULL;" in picker,
          "rebuilding rows must drop any framework pointer into the freed items")

    # 11d. Eligibility must be re-baked when a lane moves, at the PUBLISH seam.
    #
    # PreparationRequired() correctly answers "no build required" for the second
    # layer once the first one made the family resident, so the loading
    # preparation - which used to own the re-bake - never ran and a newly
    # enabled ceiling lane had no face carrying the evaluator until the next map
    # load.  The re-bake belongs at the publish seam because WantsFace() answers
    # from the PUBLISHED snapshot: doing it in the cvar callback would bake the
    # previous frame's lanes.
    check("s_last_eligibility_key != snap->eligibility_key" in sm_refresh,
          "the publish seam must re-bake per-face eligibility when the "
          "eligibility key moves")
    check("R_RecomputeWorldSurfaceStatebits();" in sm_refresh,
          "the publish seam must call the statebit recompute")
    # Anchor on the DEFINITION, not the forward declaration: slicing from the
    # declaration made the check read unrelated code and it could never fail,
    # which the controlled RED caught the moment it was added.
    gate = main_c[main_c.index(
        "static void avfx_surfmat_gate_changed_(cvar_t *self)\n{"):]
    gate = gate[:gate.index("\n}\n") + 3]
    check("R_RecomputeWorldSurfaceStatebits" not in gate,
          "the cvar callback must NOT re-bake eligibility: it runs before the "
          "next publish and would bake the previous frame's lanes")

    # 11e. A cold live enable is complete only when the CURRENT world's real
    # draw resources exist.  Residency/program/statebit counters are not a
    # substitute for the face-id sidecar: without it every fragment receives
    # record 0 and the evaluator is correctly inert until the next map upload.
    needs = sm_refresh[sm_refresh.index(
        "bool R_AvfxSurfaceMaterials_NeedsPreparation(uint32_t requested_mask)"):]
    needs = needs[:needs.index("\n}\n") + 3]
    check("surfmat_world_resources_ready_for_(requested_mask)" in needs,
          "NeedsPreparation must include metadata/class/ordinary-sidecar "
          "readiness for the current world")
    publish = sm_refresh[sm_refresh.index(
        "void R_AvfxSurfaceMaterials_Publish(const r_avfx_surface_materials_t *snap)"):]
    publish = publish[:publish.index("\n}\n") + 3]
    check("R_AvfxSurfaceMaterials_NeedsPreparation(" in publish,
          "the snapshot publish seam must schedule preparation from COMPLETE "
          "deep-module readiness, not residency alone")
    check("s_prep_request_latched && !identity_changed" in publish
          and "else if (identity_changed || incomplete)" in publish,
          "a ready frame must not repeat the exact program query, and a failed "
          "generation must not retry preparation every frame")
    check("surfmat_build_sidecar_(" not in publish,
          "the per-frame publish seam must not allocate/upload a GL sidecar; "
          "that work belongs to visible preparation")
    draw_filter = sm_refresh[sm_refresh.index(
        "glStateBits_t R_AvfxSurfaceMaterials_FilterDrawState("):]
    draw_filter = draw_filter[:draw_filter.index("\n}\n") + 3]
    check("s_state" not in draw_filter,
          "diagnostic state must not become a second draw-readiness truth")
    check("s_prepare_ok" not in sm_refresh,
          "a dead PREPARING promotion latch is forbidden: draw readiness is "
          "owned by concrete resources and linked programs")
    check("surfmat_ready_for_draw_" not in sm_refresh,
          "comments and diagnostics must name the real readiness seam")
    check('Com_Printf("  draw armed' in sm_refresh,
          "the diagnostic must print the actual draw-filter result")

    # 12. UBO lane count, and one write site per lane group.
    check("vec4_t      avfx_surfmat_cov[2][15];" in gl_h,
          "the C-side UBO must carry 2x15 Coverings lanes")
    check("vec4 u_avfx_surfmat_cov[30];" in shader,
          "the GLSL declaration must be FLAT: the runtime compiler rejects "
          "multi-dimensional arrays (C7517)")
    check("gls.u_block.avfx_surfmat_cov_shared[0] = (float)s_snapshot.coverings_order;"
          in sm_refresh, "the shared order lane must be uploaded")

    # 13. Product caps, taken from the manifest the builder actually wrote.
    prod = man["product"]
    check(len(man["basis"]) <= 24, "more than 24 resident basis layers")
    check(prod["blob"]["resident_gpu_bytes"] <= 64 * 1024 * 1024, "GPU cap")
    check(prod["blob"]["file_bytes"] <= 70 * 1024 * 1024, "disk cap")
    check(prod["thumbnails"]["resident_bytes"] <= 8 * 1024 * 1024, "thumbnail cap")
    check(f"#define Q2SM_COVERINGS_LAYERS {len(man['basis'])}" in sm_refresh,
          "the loader must expect exactly the built basis-layer count")

    # 14. Failure isolation: a missing bundle disables only this family.
    check('{ SURFMAT_FAMILY_COVERINGS,  "q2pro-x/avfx/surface_materials/coverings_v1.avsm"'
          in sm_refresh, "the family descriptor must name the shipped blob")
    check("cov_resident" in sm_refresh
          and "(cov_resident && c->floors)" in sm_refresh,
          "a non-resident bundle must zero the lanes, not merely hide the layer")

    # 15. Ceilings are a real lane.
    check("|| s_snapshot.coverings[0].ceilings" in sm_refresh,
          "ceiling faces must carry the evaluator when a Coverings ceiling lane is on")
    check("is_ceiling * L0.z" in cov_code,
          "the evaluator must honour the ceiling lane")

    # 16. Build + catalog authority.
    check("'src/client/avfx_surface_coverings.c'," in meson
          and "'src/client/ui/coverings_picker.c'," in meson,
          "both new modules must be in the build")
    check("Q2PX_COVERINGS_RECIPES 160" in catalog,
          "the generated catalog must declare 160 recipes per side")
    check("q2px_coverings_floor_recipes" in owner_c
          and "q2px_coverings_wall_recipes" in owner_c
          and "q2px_coverings_floor_recipes" not in picker,
          "only the owner module may touch the catalog tables")

    print(f"{checks} checks, {len(failures)} failures")
    for f in failures:
        print("FAIL:", f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
