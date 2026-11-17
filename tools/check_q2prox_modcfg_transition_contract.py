#!/usr/bin/env python3
"""Guard mod-profile teardown across target switches and managed writes.

The old profile is a runtime overlay.  It must be rolled back before the
filesystem writes or loads any managed cfg for the next mod; doing it after
FS_AddConfigFiles loses ownership and can persist the old profile into the
player's real Q2PRO-X configs.  This is the exact OpenTDM -> OpenFFA/no-default
regression reported by the PO on 2026-08-03.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        raise AssertionError(f"missing function {signature}")
    brace = text.find("{", start)
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[brace + 1:pos]
    raise AssertionError(f"unterminated function {signature}")


failures = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


glue = read("src/client/q2prox_modcfg.c")
api = read("inc/client/q2prox_modcfg.h")
client_api = read("inc/client/client.h")
files = read("src/common/files.c")
menu = read("src/client/ui/modcfg_presets.c")
main = read("src/client/main.c")
migration = read("src/client/q2prox_legacy_migration.c")

switch = body(files, "static void fs_game_changed(cvar_t *self)")
pre = "Q2PROX_ModCfg_BeforeTargetChange(fs_game->string);"
restart = "CL_RestartFilesystem(false);"
load = "FS_AddConfigFiles(false);"
post = "Q2PROX_ModCfg_TargetChanged(fs_game->string, Q2PROX_DemoVisualActive());"

check("void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir);" in api,
      "the engine API has no pre-filesystem teardown seam")
check("void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir);" in client_api,
      "shared filesystem code cannot see the pre-target teardown seam")
check("#define Q2PROX_ModCfg_BeforeTargetChange(dir)" in client_api,
      "dedicated builds have no pre-target teardown stub")
check(pre in switch,
      "fs_game_changed does not tear down the old profile before the switch")
if all(token in switch for token in (pre, restart, load, post)):
    check(switch.index(pre) < switch.index(restart) < switch.index(load) < switch.index(post),
          "target transition order is not teardown -> restart -> load -> activate")

if "void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir)" in glue:
    before = body(glue, "void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir)")
    check("Q2PROX_ModCfgRtCancel" in before,
          "pre-switch teardown does not cancel a draining generation")
    check("modcfg_rollback();" in before,
          "pre-switch teardown does not reveal the old baseline")
else:
    failures.append("the pre-switch teardown implementation is missing")

# Key_SetBinding/Cmd_AliasSet call the provenance hooks while rollback walks
# the restore list.  Suppression is mandatory or each release shrinks the live
# list and skips entries.
rollback = body(glue, "static void modcfg_rollback(void)")
check("modcfg_restoring = true;" in rollback and
      "modcfg_restoring = false;" in rollback,
      "rollback does not suppress provenance mutation while restoring")
for signature in ("void Q2PROX_ModCfg_NoteBindWrite", "void Q2PROX_ModCfg_NoteAliasWrite"):
    hook = body(glue, signature)
    check("modcfg_restoring" in hook,
          f"{signature} can mutate the restore list during rollback")

check("bool Q2PROX_ModCfg_PersistenceSuppressed(void);" in api,
      "the persistence layer cannot distinguish transient rollback mutations")
check("bool Q2PROX_ModCfg_PersistenceSuppressed(void)" in glue,
      "the transient-mutation query is not implemented")
check("Q2PROX_ModCfg_PersistenceSuppressed()" in
      body(main, "static bool q2prox_cfg_ignore_dirty_change(void)"),
      "rollback can arm managed-config autosave")
check("!Q2PROX_ModCfg_PersistenceSuppressed()" in
      body(migration, "bool Q2PROX_Migration_BindEditShouldPersist(void)"),
      "rollback bindings can be mistaken for user edits")

# The classic menu font does not contain U+00B7; it rendered as '?' between
# the profile name and the default marker.
check('"  ·  ПО УМОЛЧАНИЮ"' not in menu and '"  ·  DEFAULT"' not in menu,
      "the default marker still uses an unsupported middle-dot glyph")
check('"  -  ПО УМОЛЧАНИЮ"' in menu and '"  -  DEFAULT"' in menu,
      "the default marker has no font-safe text replacement")

if failures:
    print(f"RED - mod-config transition contract: {len(failures)} failure(s)")
    for failure in failures:
        print("  -", failure)
    sys.exit(1)

print("GREEN - mod-profile teardown precedes FS writes/loads; rollback and marker are safe")
