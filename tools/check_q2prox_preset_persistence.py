#!/usr/bin/env python3
"""Guard trusted AVFX preset persistence when ordinary autosave is disabled."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/client/main.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"FAIL: {message}")


# A user-selected preset is an explicit, trusted mass change.  Trust must be a
# pending transaction, not a short wall-clock window: with
# cl_q2prox_cfg_autosave=0 there may be no write until normal shutdown.
require("q2prox_cfg_trusted_change_pending" in MAIN,
        "preset trust is not represented as a pending save transaction")
require("q2prox_cfg_preset_bypass_until" not in MAIN,
        "preset trust still expires by time before a config is written")

apply = re.search(
    r"static void q2prox_cfg_preset_apply_f\(void\)\s*\{(?P<body>.*?)\n\}",
    MAIN, re.DOTALL)
require(apply is not None and
        "q2prox_cfg_trusted_change_pending = true" in apply.group("body"),
        "loading a preset does not arm the pending trusted-save transaction")

arm = re.search(
    r"void CL_Q2ProxCfgArmTrustedReset\(void\)\s*\{(?P<body>.*?)\n\}",
    MAIN, re.DOTALL)
require(arm is not None and
        "q2prox_cfg_trusted_change_pending = true" in arm.group("body"),
        "explicit AVFX reset does not use the same durable trust transaction")

# Both debounced autosave and the normal shutdown/filesystem writer must select
# PRESET_APPLY while that transaction is pending.  The pending bit may only be
# consumed after at least one real config write reports success.
for token in (
    "q2prox_cfg_effective_save_reason",
    "Q2PROX_SAVE_PRESET_APPLY",
    "q2prox_cfg_consume_trusted_change",
    "wrote_config",
):
    require(token in MAIN, f"trusted preset save lifecycle missing: {token}")

require(re.search(
    r"if\s*\(\s*wrote_config\s*\)\s*"
    r"q2prox_cfg_consume_trusted_change\(\s*\)\s*;",
    MAIN, re.DOTALL) is not None,
    "preset trust can be consumed without a successful config write")

print("PASS: trusted preset changes survive autosave=0 until a successful config write")
