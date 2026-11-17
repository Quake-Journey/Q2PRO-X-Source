#!/usr/bin/env python3
"""Guard live refresh of every open mod-config menu ancestor after mutation."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "src/client/ui/modcfg_presets.c").read_text(encoding="utf-8")


def function_body(signature: str) -> str:
    # Match a definition, not a forward declaration with the same signature.
    match = re.search(re.escape(signature) + r"\s*\{", SRC)
    if not match:
        return ""
    brace = SRC.find("{", match.start())
    depth = 0
    for pos in range(brace, len(SRC)):
        if SRC[pos] == "{":
            depth += 1
        elif SRC[pos] == "}":
            depth -= 1
            if depth == 0:
                return SRC[brace + 1:pos]
    return ""


def main() -> int:
    after = function_body("static void mp_after_mutation(void)")
    rebuild = function_body("static void MP_RebuildRootPage(void)")
    build = function_body("static void MP_BuildRootPage(void)")

    checks = {
        "every successful mutation rebuilds the root menu":
            "MP_RebuildRootPage();" in after,
        "root rebuild uses the current catalog":
            "MP_BuildRootPage();" in rebuild,
        "root rebuild preserves the selected mod":
            "QMF_HASFOCUS" in rebuild and "Menu_SetFocus" in rebuild,
        "root labels are derived from current default_slot":
            "ts->default_slot" in build,
        "target and slot pages still rebuild":
            "MP_RebuildTargetPage(s_target);" in after and
            "MP_RebuildSlotPage();" in after,
    }

    failures = [name for name, ok in checks.items() if not ok]
    for name, ok in checks.items():
        print(("PASS" if ok else "FAIL") + ": " + name)
    if failures:
        print(f"Mod-config parent refresh contract: RED ({len(failures)} failures)")
        return 1
    print("Mod-config parent refresh contract: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
