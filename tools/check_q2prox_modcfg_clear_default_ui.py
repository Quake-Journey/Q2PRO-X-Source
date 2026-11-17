#!/usr/bin/env python3
"""Guard the user-visible way to clear a mod's automatic profile.

Once a slot is made default, the detail page must expose an explicit action
that clears default_slot without deleting the profile.  This is the exact
irreversible-menu regression reported by the PO on 2026-08-03.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MENU = (ROOT / "src/client/ui/modcfg_presets.c").read_text(encoding="utf-8")

failures = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


check("Не загружать автоматически" in MENU,
      "the Russian profile page has no action to clear automatic loading")
check("Do not load automatically" in MENU,
      "the English profile page has no action to clear automatic loading")
check(re.search(r"Q2PROX_ModCfg_SetDefault\s*\([^,]+,\s*0\s*,", MENU) is not None,
      "the UI never clears default_slot through the typed catalog API")
check(re.search(r"default_slot\s*==\s*(?:mp_dialog_)?slot", MENU) is not None,
      "the clear-default action is not limited to the current default slot")

if failures:
    print(f"RED - mod-config clear-default UI: {len(failures)} failure(s)")
    for failure in failures:
        print("  -", failure)
    sys.exit(1)

print("GREEN - a default profile can be made manual again without deletion")
