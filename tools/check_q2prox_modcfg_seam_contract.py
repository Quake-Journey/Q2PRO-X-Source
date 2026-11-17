#!/usr/bin/env python3
"""Static contract guard for the Q2PRO-X 1.5 mod-config presets ENGINE SEAM.

The two pure cores are proven behaviourally by their own harnesses.  What only
a static guard can prove is that the engine still routes through them: that the
preset really has its own command buffer, that provenance is recorded where the
OLD value is still readable, that automatic writers ask for the baseline, and
that the menu never re-implements a rule the core owns.

    python tools/check_q2prox_modcfg_seam_contract.py
    python tools/check_q2prox_modcfg_seam_contract.py --selftest
"""

import re
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Every file run_checks() reads; the selftest copies exactly these.
INPUTS = [
    "src/client/q2prox_modcfg.c",
    "src/common/cmd.c",
    "inc/common/cmd.h",
    "src/common/cvar.c",
    "src/client/keys.c",
    "inc/client/keys.h",
    "src/common/files.c",
    "src/common/common.c",
    "src/client/main.c",
    "src/client/ui/modcfg_presets.c",
    "src/client/ui/menu.c",
    "src/common/q2prox_modcfg_runtime.c",
    "src/common/q2prox_modcfg_catalog.c",
    "inc/common/q2prox_modcfg_catalog.h",
    "inc/client/q2prox_modcfg.h",
    "src/client/ui/q2pro-x.menu2",
    "src/client/ui/q2pro-x.menu",
    "src/client/ui/q2pro-x-mp.menu2",
    "meson.build",
]

FAILURES = []
CHECKS = 0


def check(ok, what):
    global CHECKS
    CHECKS += 1
    if not ok:
        FAILURES.append(what)


def read(rel, root=ROOT):
    return (root / rel).read_text(encoding="utf-8", errors="replace")


def run_checks(root=ROOT):
    global FAILURES, CHECKS
    FAILURES = []
    CHECKS = 0

    glue = read("src/client/q2prox_modcfg.c", root)
    cmd = read("src/common/cmd.c", root)
    cmdh = read("inc/common/cmd.h", root)
    cvar = read("src/common/cvar.c", root)
    keys = read("src/client/keys.c", root)
    keysh = read("inc/client/keys.h", root)
    files = read("src/common/files.c", root)
    common = read("src/common/common.c", root)
    main = read("src/client/main.c", root)
    menu = read("src/client/ui/modcfg_presets.c", root)
    menu_core = read("src/client/ui/menu.c", root)
    rt = read("src/common/q2prox_modcfg_runtime.c", root)
    cat = read("src/common/q2prox_modcfg_catalog.c", root)
    cath = read("inc/common/q2prox_modcfg_catalog.h", root)
    api = read("inc/client/q2prox_modcfg.h", root)

    # ---- the preset owns a real, separate command buffer ----------------
    check("static cmdbuf_t                 modcfg_buffer;" in glue
          or re.search(r"static\s+cmdbuf_t\s+modcfg_buffer;", glue) is not None,
          "the preset has its own cmdbuf_t")
    check("modcfg_buffer.maxsize = sizeof(modcfg_text)" in glue,
          "the tagged buffer has its own text storage")
    check("Cbuf_Frame(&modcfg_buffer)" in glue,
          "the tagged buffer ticks its OWN wait counter")
    check("Cbuf_Execute(&modcfg_buffer)" in glue,
          "the tagged buffer is drained separately from the main buffer")
    # Provenance must be buffer IDENTITY plus an exact live generation, never
    # a process-wide bool.
    check("cmd_current == &modcfg_buffer" in glue,
          "overlay context is decided by buffer identity")
    check(re.search(r"cmd_current == &modcfg_buffer\s*\n\s*&& Q2PROX_ModCfgRtIsLive",
                    glue) is not None,
          "overlay context also requires the exact live generation")
    check("if (buf != &modcfg_buffer)" in glue,
          "the command filter only judges the tagged lineage")

    # ---- nested exec stays inside the segment ---------------------------
    check("int Cmd_ExecuteFileInto(cmdbuf_t *dst" in cmd,
          "Cmd_ExecuteFileInto exists")
    check("int Cmd_ExecuteFileInto(cmdbuf_t *dst" in cmdh,
          "Cmd_ExecuteFileInto is declared")
    check("buf = dst ? dst : &cmd_buffer;" in cmd,
          "the destination buffer is the caller's, not hardcoded")
    check("Cmd_ExecuteFileInto(Q2PROX_ModCfg_ExecTargetBuffer(), buffer, 0)" in cmd,
          "a nested exec inherits the preset's segment")
    check("Cmd_ExecuteFileInto(&cmd_buffer, path, flags)" in cmd,
          "the stock Cmd_ExecuteFile still uses the main buffer")

    # ---- the policy is consulted BEFORE the command can act -------------
    filter_at = cmd.find("Q2PROX_ModCfg_FilterCommand(buf)")
    find_at = cmd.find("cmd = Cmd_Find(cmd_argv[0]);")
    check(filter_at != -1, "Cmd_ExecuteCommand consults the policy")
    check(filter_at != -1 and find_at != -1 and filter_at < find_at,
          "the policy runs before any handler is dispatched")
    # ...and the tables live in exactly one place.
    check("Q2PROX_ModCfgCommandPolicy" in rt,
          "the deny/defer authority lives in the pure core")
    for name in ("fs_restart", "writeconfig", "quit", "resetall",
                 "q2prox_modcfg_load", "vid_restart", "connect", "map"):
        check(('"%s",' % name) in rt,
              "the policy table still lists `%s`" % name)
    check("Q2PX_MODCFG_CMD_BLOCK" not in glue.replace(
              "case Q2PX_MODCFG_CMD_BLOCK:", ""),
          "the glue does not re-decide the block verdict")
    for banned in ('"fs_restart"', '"writeconfig"', '"vid_restart"'):
        check(banned not in glue,
              "the glue has no private copy of %s" % banned)
        check(banned not in menu,
              "the menu has no private copy of %s" % banned)

    # ---- provenance is captured where the OLD value is readable ---------
    check(cvar.count(
              "Q2PROX_ModCfg_NoteCvarWrite(var->name, var->string, value)") == 2,
          "every cvar write path passes the pre-write value as the baseline")
    check("Q2PROX_ModCfg_NoteCvarWrite(var_name, NULL, value)" in cvar,
          "a cvar that did not exist has no baseline")
    note_at = keys.find("Q2PROX_ModCfg_NoteBindWrite(keynum, keybindings[keynum], binding)")
    free_at = keys.find("Z_Free(keybindings[keynum]);")
    check(note_at != -1, "the bind hook passes the previous binding")
    check(note_at != -1 and free_at != -1 and note_at < free_at,
          "the bind baseline is read BEFORE the old binding is freed")
    check("Q2PROX_ModCfg_NoteAliasWrite(name, Cmd_AliasCommand(name))" in cmd,
          "the alias hook passes the previous body")
    check("Q2PROX_ModCfg_NoteAliasWrite(s, a->value)" in cmd,
          "an explicit unalias is an alias write too")
    # Outside the lineage the SAME hooks release ownership.
    check("Q2PROX_ModCfgRtReleaseCvar(&modcfg_rt, name)" in glue,
          "an explicit cvar edit releases overlay ownership")
    check("Q2PROX_ModCfgRtReleaseBind(&modcfg_rt, keynum)" in glue,
          "an explicit bind edit releases overlay ownership")
    check("Q2PROX_ModCfgRtReleaseAlias(&modcfg_rt, name)" in glue,
          "an explicit alias edit releases overlay ownership")

    # ---- automatic writers serialise the baseline -----------------------
    check("Q2PROX_ModCfg_CvarWriteValue(var->name, &baseline)" in cvar,
          "the managed cvar writer asks for the baseline")
    check("void Key_WriteBindingsEx(qhandle_t f, bool persistent_baseline)" in keys,
          "the bind writer can be asked for the baseline")
    check("Q2PROX_ModCfg_BindWriteValue(i, &baseline)" in keys,
          "the bind writer really consults the overlay")
    check("Key_WriteBindingsEx(f, true)" in main,
          "the Q2PRO-X bindings snapshot writes the baseline bind state")
    check("Key_WriteBindings(f);" in main,
          "explicit writeconfig still exports the live state")
    check("Key_WriteBindingsEx(qhandle_t f, bool persistent_baseline)" in keysh,
          "the baseline bind writer is declared")

    # ---- overlay values never arm managed autosave ----------------------
    # The profile is a runtime overlay.  Its cvar/bind values are allowed to
    # affect the live game, but they must never make the GLOBAL/LOCAL writers
    # persist anything.  A later console/menu edit runs outside this tagged
    # lineage and must still clear the failed-save latch and autosave normally.
    check("static bool q2prox_cfg_ignore_dirty_change(void)" in main,
          "managed autosave has one provenance gate")
    check("Q2PROX_ModCfg_PersistenceSuppressed()" in main[main.find(
              "static bool q2prox_cfg_ignore_dirty_change(void)"):
              main.find("void Q2PROX_MarkDirty(void)")],
          "the provenance gate excludes profile apply and rollback")
    for marker in ("Q2PROX_MarkDirty", "Q2PROX_MarkDirtyScope",
                   "Q2PROX_MarkDirtyScopeBinds", "Q2PROX_MarkBindingsDirty"):
        start = main.find("void %s(" % marker)
        end = main.find("\n}\n", start)
        body = main[start:end] if start != -1 and end != -1 else ""
        check("q2prox_cfg_ignore_dirty_change()" in body,
              "%s rejects non-persistent profile lineage" % marker)

    # A safe-save rejection is a terminal result for the current dirty
    # revision.  Retrying the same bytes every frame caused 1023 identical
    # console lines in the PO's supplied opentdm condump.  A fresh real edit
    # re-opens exactly its affected scope.
    for scope in ("global", "local", "demo_visual", "bindings"):
        latch = "q2prox_cfg_autosave_blocked_%s" % scope
        check("static bool      %s;" % latch in main,
              "%s autosave has a failed-revision latch" % scope)
        check("!%s" % latch in main[main.find(
                  "/* Q2PRO-X config autosave with 500 ms debounce"):
                  main.find("if (ref_frame)")],
              "%s autosave skips an unchanged rejected revision" % scope)
        check("%s = true;" % latch in main[main.find(
                  "/* Q2PRO-X config autosave with 500 ms debounce"):
                  main.find("if (ref_frame)")],
              "%s rejection latches the failed revision" % scope)
        check("%s = false;" % latch in main,
              "a fresh %s edit can re-open autosave" % scope)

    # ---- the activation seam --------------------------------------------
    startup_at = common.find("Q2PROX_ModCfg_StartupActivate();")
    late_at = common.find("if (!Com_AddLateCommands()) {")
    check(startup_at != -1, "startup activation is requested")
    check(startup_at != -1 and late_at != -1 and startup_at < late_at,
          "startup activation is queued BEFORE the late +map/+connect")
    check("modcfg_startup_armed" in glue,
          "startup activation is armed explicitly")
    check(re.search(r"if \(!modcfg_startup_armed\)\s*\n\s*return;\s*\n\s*"
                    r"modcfg_startup_armed = false;", glue) is not None,
          "the startup arming flag is consumed exactly once")
    check("Q2PROX_ModCfg_TargetChanged(fs_game->string" in files,
          "a gamedir change reaches the activation seam")
    tgt_at = files.find("Q2PROX_ModCfg_TargetChanged(fs_game->string")
    resolve_at = files.find("fs_game_switching = false;")
    check(tgt_at != -1 and resolve_at != -1 and resolve_at < tgt_at,
          "activation happens after the switch is fully finished")
    check("Q2PROX_DemoVisualActive()" in files[max(0, tgt_at - 400):tgt_at + 200],
          "a demo-driven switch is reported to the seam")
    check(re.search(r"if \(modcfg_have_active_gamedir\s*\n\s*&& !Q_stricmp\("
                    r"modcfg_active_gamedir, gamedir\)\) \{\s*\n\s*return;",
                    glue) is not None,
          "activation happens once per target, not once per map")
    check("if (demo_driven) {" in glue,
          "a demo-driven switch does not auto-apply a profile")

    # ---- the parked causal tail -----------------------------------------
    check("modcfg_park_tail" in glue and "modcfg_release_tail" in glue,
          "the causal tail is parked and released")
    check("cmd_buffer.cursize = 0;" in glue,
          "parking really takes the tail out of the main buffer")
    check("Cbuf_InsertText(&cmd_buffer, modcfg_parked)" in glue,
          "the tail is restored ahead of anything queued later")
    check("modcfg_drop_tail" in glue,
          "a cancelled generation drops its tail")

    # ---- the menu is not an authority -----------------------------------
    check("Q2PROX_ModCfgValidateName" in menu and
          "Q2PROX_ModCfgValidatePath" in menu,
          "the menu validates through the core")
    check("Q2PROX_ModCfg_SaveSlot" in menu,
          "the menu saves through the typed API")
    check("Menu_Init(" in menu,
          "the menu rebuilds in full after a mutation")
    check(re.search(r"static void mp_after_mutation\(void\)\s*\{[^}]*"
                    r"MP_RebuildTargetPage\(s_target\);[^}]*"
                    r"MP_RebuildSlotPage\(\);[^}]*\}", menu) is not None,
          "both pages are rebuilt after a mutation")
    check("Menu_SetFocus(item)" in menu,
          "the cursor position is restored after the rebuild")
    check("ПО УМОЛЧАНИЮ" in menu and "DEFAULT" in menu,
          "the default marker has RU and EN text")
    # A pseudo-column padded with spaces is ragged in a proportional font.
    check(not re.search(r'"%-\d+s', menu),
          "no row is laid out with space-padded pseudo-columns")
    check("s->generic.type    = MTYPE_STATIC" not in menu
          and "MTYPE_STATIC;" not in menu,
          "captions are section headers, not stray centred static rows")
    check("QMF_SECTION_HEADER" in menu,
          "the pages use real section headers")
    check("Q2PROX_ModCfg_SlotFileExists" in menu,
          "a missing file is marked rather than silently cleared")
    check("uis.pendingRefresh" not in menu,
          "a default change is a real rebuild, not a pending refresh")

    # ---- saved live-settings column -------------------------------------
    # These are typed, Q2PRO-X-owned snapshots.  They are not disguised
    # file-profile slots with a player-editable path.
    check(re.search(r"#define\s+Q2PX_MODCFG_FILE_SLOTS\s+4", cath) is not None and
          re.search(r"#define\s+Q2PX_MODCFG_SNAPSHOT_SLOTS\s+4", cath) is not None and
          "(Q2PX_MODCFG_FILE_SLOTS + Q2PX_MODCFG_SNAPSHOT_SLOTS)" in cath,
          "each mod exposes four file profiles plus four saved-settings slots")
    check("Q2PROX_ModCfgSnapshotPath" in cath and
          "q2pro-x/modcfg-snapshots/settings-1.cfg" in cat and
          "q2pro-x/modcfg-snapshots/settings-4.cfg" in cat,
          "saved settings use deterministic Q2PRO-X-owned paths")
    check("Q2PROX_ModCfg_SaveSnapshot" in api and
          "Q2PROX_WriteModCfgSnapshot(path)" in glue,
          "the UI reaches a typed snapshot API and the safe snapshot writer")
    check("q2prox_write_atomic(rel_path" in main and
          "Q2PROX_SAVE_EXPLICIT_SAVE" in main and
          "Key_WriteBindingsEx(f, false)" in main and
          "CVAR_WRITE_USER_EXPORT" in main,
          "saved settings atomically export the effective live state")
    check("MP_DLG_SNAPSHOT_SAVE" in menu and
          "Q2PROX_ModCfg_SaveSnapshot" in menu and
          "mp_dlg_open(MP_DLG_SNAPSHOT_SAVE, body, prefill, NULL)" in menu,
          "the snapshot dialog asks for a name but never exposes its owned path")
    check('"Файловые конфиги"' in menu and
          '"Профили настроек"' in menu and
          "MP_TargetSize" in menu,
          "file profiles and settings profiles render as two real columns")
    check("current->id <= 4" in menu_core and
          "current->id + dir * 4" in menu_core and
          "first = current->id > 4 ? 5 : 1" in menu_core,
          "keyboard navigation understands the two-column target page")
    check("ts->default_slot == slot" in menu and
          "One profile from either column can be the default" in menu,
          "both columns share one unambiguous per-mod default")

    # ---- no write-through anywhere in the new path ----------------------
    for src, label in ((glue, "the glue"), (cat, "the catalog core"),
                       (rt, "the runtime core")):
        for banned in ("FILE_FLAG_WRITE_THROUGH", "MOVEFILE_WRITE_THROUGH",
                       "FlushFileBuffers", "fsync"):
            check(banned not in src,
                  "%s has no %s" % (label, banned))

    # ---- the catalog is written byte-faithfully --------------------------
    # The commit proves the temp file is byte-identical to what was rendered.
    # A text-mode handle expands every LF to CRLF on Windows, so the bytes on
    # disk could never match and EVERY save would be refused.  (PO bug, 2026-08-03.)
    check(re.search(r"FS_OpenFile\(path, &f, FS_MODE_WRITE \| FS_PATH_BASE\);",
                    glue) is not None,
          "the catalog is written in BINARY mode, not text mode")
    check("FS_MODE_WRITE | FS_PATH_BASE | FS_FLAG_TEXT" not in glue,
          "the catalog writer does not translate line endings")

    # ---- read-only safety ------------------------------------------------
    check("Com_ConfigWriteProtected()" in glue,
          "the catalog commit honours the read-only latch")
    check("if (readonly) {" in cat,
          "the commit refuses before it writes anything")

    # ---- menus ----------------------------------------------------------
    for rel in ("src/client/ui/q2pro-x.menu2", "src/client/ui/q2pro-x.menu",
                "src/client/ui/q2pro-x-mp.menu2"):
        text = read(rel, root)
        check("pushmenu q2prox_modcfg" in text,
              "%s links the mod-configs page" % rel)
        check("Import missing legacy settings..." in text,
              "%s renames the legacy-import page" % rel)
        check("Unified Q2PRO-X settings..." not in text,
              "%s drops the old full-re-sync wording" % rel)
        check("bind fallback" not in text and
              "пересинхронизация" not in text,
              "%s no longer promises a bind-fallback re-sync" % rel)
        for i, line in enumerate(text.split("\n"), 1):
            if len(line.encode("utf-8")) > 1023:
                check(False, "%s line %d exceeds 1023 bytes" % (rel, i))
        check(True, "%s stays inside the 1023-byte line limit" % rel)

    for rel in ("src/client/ui/q2pro-x.menu2",
                "src/client/ui/q2pro-x-mp.menu2"):
        text = read(rel, root)
        online = text.split("begin j_online_setup", 1)[-1].split("\nend", 1)[0]
        mods = text.split("begin q2prox_mods\n", 1)[-1].split("\nend", 1)[0]
        check("pushmenu q2prox_mods" in online and "pushmenu q2prox_modcfg" in mods,
              "%s reaches mod profiles through Mod Settings from Online Play Setup" % rel)

    # ---- build wiring ----------------------------------------------------
    meson = read("meson.build", root)
    for rel in ("src/common/q2prox_modcfg_catalog.c",
                "src/common/q2prox_modcfg_runtime.c",
                "src/client/q2prox_modcfg.c",
                "src/client/ui/modcfg_presets.c"):
        check("'%s'," % rel in meson, "%s is in the build" % rel)


# Each mutation reintroduces a defect the seam contract forbids.
MUTATIONS = [
    ("src/common/cmd.c",
     "    if (Q2PROX_ModCfg_FilterCommand(buf))\n        return;",
     "",
     "the deny/defer authority is never consulted"),
    ("src/common/cmd.c",
     "    buf = dst ? dst : &cmd_buffer;",
     "    buf = &cmd_buffer;",
     "a nested exec escapes the tagged segment"),
    ("src/common/cvar.c",
     "Q2PROX_ModCfg_NoteCvarWrite(var->name, var->string, value);",
     "Q2PROX_ModCfg_NoteCvarWrite(var->name, value, value);",
     "the cvar baseline becomes the value being written"),
    ("src/common/cvar.c",
     "            if (Q2PROX_ModCfg_CvarWriteValue(var->name, &baseline))\n"
     "                s = baseline;",
     "            (void)baseline;",
     "the managed writer serialises the overlay instead of the baseline"),
    ("src/client/keys.c",
     "            if (Q2PROX_ModCfg_BindWriteValue(i, &baseline))\n"
     "                cmd = baseline;",
     "            (void)baseline;",
     "the generated config serialises the preset's binds"),
    ("src/client/main.c",
     "    Key_WriteBindingsEx(f, true);",
     "    Key_WriteBindingsEx(f, false);",
     "the automatic writer stops asking for the baseline"),
    ("src/client/main.c",
     "        || Q2PROX_ModCfg_PersistenceSuppressed();",
     "        ;",
     "the mod-profile apply or rollback can arm managed autosave"),
    ("src/client/main.c",
     "                q2prox_cfg_autosave_blocked_local = true;",
     "                q2prox_cfg_autosave_blocked_local = false;",
     "an unchanged rejected local snapshot is retried forever"),
    ("src/client/q2prox_modcfg.c",
     "    Cbuf_Frame(&modcfg_buffer);",
     "",
     "the preset's own wait counter never ticks"),
    ("src/client/q2prox_modcfg.c",
     "    if (buf != &modcfg_buffer)\n        return false;",
     "    if (false)\n        return false;",
     "console and stufftext commands are judged as preset commands"),
    ("src/client/q2prox_modcfg.c",
     "    return cmd_current == &modcfg_buffer\n"
     "        && Q2PROX_ModCfgRtIsLive(&modcfg_rt, modcfg_rt.generation);",
     "    return Q2PROX_ModCfgRtIsLive(&modcfg_rt, modcfg_rt.generation);",
     "overlay ownership stops depending on the buffer identity"),
    ("src/client/q2prox_modcfg.c",
     "    if (!modcfg_startup_armed)\n        return;\n"
     "    modcfg_startup_armed = false;",
     "    if (!modcfg_startup_armed)\n        return;",
     "the startup arming flag can be consumed more than once"),
    ("src/client/q2prox_modcfg.c",
     "    if (modcfg_have_active_gamedir\n"
     "     && !Q_stricmp(modcfg_active_gamedir, gamedir)) {\n        return;\n    }",
     "    if (false) {\n        return;\n    }",
     "a map change inside the same mod re-applies the profile"),
    ("src/client/q2prox_modcfg.c",
     "    Cbuf_InsertText(&cmd_buffer, modcfg_parked);",
     "",
     "the parked causal tail is never released"),
    ("src/client/ui/modcfg_presets.c",
     "    MP_RebuildTargetPage(s_target);\n    MP_RebuildSlotPage();",
     "",
     "the menu does not rebuild after a mutation"),
    ("src/client/ui/modcfg_presets.c",
     'mp_add_section_id(menu, ru ? "Сохранённые настройки" : "Saved settings",',
     'mp_add_section_id(menu, ru ? "Файловые конфиги" : "Config files",',
     "the second column loses its distinct saved-settings identity"),
    ("src/common/common.c",
     "    Q2PROX_ModCfg_StartupActivate();",
     "",
     "startup activation never happens"),
    ("src/client/q2prox_modcfg.c",
     "    FS_OpenFile(path, &f, FS_MODE_WRITE | FS_PATH_BASE);",
     "    FS_OpenFile(path, &f, FS_MODE_WRITE | FS_PATH_BASE | FS_FLAG_TEXT);",
     "the catalog is written through a line-ending-translating handle"),
]


def selftest():
    reds = 0
    problems = []
    print("controlled RED matrix:")
    for rel, needle, repl, label in MUTATIONS:
        src = read(rel)
        if needle not in src:
            print("  ????  %s (anchor missing)" % label)
            problems.append("anchor missing: %s" % label)
            continue
        with tempfile.TemporaryDirectory() as td:
            work = Path(td) / "tree"
            # Copy ONLY the files the checks read: the repository also holds
            # hundreds of megabytes of reference art.
            for f in INPUTS:
                dst = work / f
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(ROOT / f, dst)
            (work / rel).write_text(src.replace(needle, repl, 1),
                                    encoding="utf-8")
            run_checks(work)
            if FAILURES:
                reds += 1
                print("  RED   %s" % label)
                print("        first: %s" % FAILURES[0])
            else:
                print("  GREEN (BAD) %s" % label)
                problems.append("stayed GREEN: %s" % label)
    return reds, problems


def main():
    if "--selftest" in sys.argv:
        run_checks()
        if FAILURES:
            print("MODCFG SEAM: RED before the matrix even starts")
            for f in FAILURES:
                print("  -", f)
            return 1
        reds, problems = selftest()
        print("\ncontrolled RED: %d/%d detected" % (reds, len(MUTATIONS)))
        if problems or reds != len(MUTATIONS):
            for problem in problems:
                print("  -", problem)
            return 1
        return 0

    run_checks()
    print("Q2PRO-X mod-config seam contract: %d checks" % CHECKS)
    if FAILURES:
        print("RED — %d failed:" % len(FAILURES))
        for f in FAILURES:
            print("  -", f)
        return 1
    print("GREEN")
    return 0


if __name__ == "__main__":
    sys.exit(main())
