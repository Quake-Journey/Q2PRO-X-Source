#!/usr/bin/env python3
"""Guard truthful console reporting for manual and default mod profiles."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "src/client/q2prox_modcfg.c").read_text(encoding="utf-8")


def function_body(signature: str) -> str:
    suffix = r"[^;{]*\{" if signature.endswith("(") else r"\s*\{"
    match = re.search(re.escape(signature) + suffix, SRC)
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
    activate = function_body("static q2px_modcfg_result_t modcfg_activate(")
    default = function_body(
        "static void modcfg_apply_default_for(const char *gamedir, bool park_tail)"
    )
    manual = function_body(
        "q2px_modcfg_result_t Q2PROX_ModCfg_LoadSlot(q2px_modcfg_target_t target,\n"
        "                                            int slot, const char **out_reason)"
    )
    frame = function_body("void Q2PROX_ModCfg_Frame(void)")
    report = function_body("static void modcfg_report_loaded(void)")

    checks = {
        "activation origin has separate manual and default values":
            "MODCFG_ACTIVATION_MANUAL" in SRC and
            "MODCFG_ACTIVATION_DEFAULT" in SRC,
        "manual menu/command loads are tagged manual":
            "MODCFG_ACTIVATION_MANUAL" in manual,
        "automatic default loads are tagged default":
            "MODCFG_ACTIVATION_DEFAULT" in default,
        "activation snapshots the origin for asynchronous completion":
            bool(activate) and "modcfg_active_origin = origin;" in activate,
        "activation snapshots the profile name for asynchronous completion":
            "Q_strlcpy(modcfg_active_name, sl->name" in activate and
            "modcfg_active_name" in report,
        "success is reported only after the runtime generation commits":
            "Q2PROX_ModCfgRtCommit" in frame and
            "modcfg_report_loaded();" in frame and
            frame.index("Q2PROX_ModCfgRtCommit") < frame.index("modcfg_report_loaded();"),
        "manual report explicitly says it was manually loaded":
            "loaded manually" in report,
        "default report explicitly identifies automatic default loading":
            "default mod profile" in report and "loaded automatically" in report,
        "premature generic applied message is gone from activation":
            "applied from the" not in activate,
    }

    failures = [name for name, ok in checks.items() if not ok]
    for name, ok in checks.items():
        print(("PASS" if ok else "FAIL") + ": " + name)
    if failures:
        print(f"Mod-config load reporting contract: RED ({len(failures)} failures)")
        return 1
    print("Mod-config load reporting contract: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
