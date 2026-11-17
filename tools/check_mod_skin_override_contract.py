#!/usr/bin/env python3
"""Static regression guard for Q2PRO-X mod-local skin overrides."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MSO = (ROOT / "src/client/mod_skin_override.c").read_text(encoding="utf-8")
MAIN = (ROOT / "src/client/main.c").read_text(encoding="utf-8")
MENUS = [
    (ROOT / "src/client/ui/q2pro-x.menu").read_text(encoding="utf-8"),
    (ROOT / "src/client/ui/q2pro-x.menu2").read_text(encoding="utf-8"),
    (ROOT / "src/client/ui/q2pro-x-mp.menu2").read_text(encoding="utf-8"),
]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"RED: {message}")
    print(f"GREEN: {message}")


require(
    'Q_stricmp(model_skin, "male/death")' in MSO
    and 'return "male/deaddude";' in MSO,
    "legacy male/death is a read-time alias for the stock male/deaddude skin",
)
alias_call = MSO.find("model_skin = mso_canonical_model_skin_(model_skin);")
parse_call = MSO.find("const char *slash = strchr(model_skin, '/');")
require(0 <= alias_call < parse_call, "skin alias is applied before asset paths are parsed")

refresh = MSO.split("void MSO_RefreshCaches(void)", 1)[1].split(
    "static void mso_cvar_changed_", 1
)[0]
master_gate = refresh.find(
    "if (!cl_mod_skin_override || !cl_mod_skin_override->integer)"
)
first_build = refresh.find("MSO_BuildClientinfo(")
require(0 <= master_gate < first_build, "mod-local master-off exits before self/others asset registration")
require(0 <= refresh.find("PA_RefreshAssets();") < master_gate,
        "named-player assets refresh independently of the mod-local master")
require(
    "cl_mod_skin_override_apply_self->integer" in refresh
    and "cl_mod_skin_override_apply_others->integer" in refresh,
    "self and others cache builds retain independent apply gates",
)
require("if (cls.state < ca_loading)" in refresh, "cache gate matches renderer loading state")

for index, menu in enumerate(MENUS, start=1):
    require('"male / deaddude" "male/deaddude"' in menu,
            f"menu {index} offers the real stock deaddude asset")
    require('"male / death" "male/death"' not in menu,
            f"menu {index} no longer creates invalid male/death values")

policy = MAIN.split("void CL_OnSkinPolicyChanged(void)", 1)[1].split(
    "/* Demo-playback skin-restriction override", 1
)[0]
require(
    policy.find("CL_LoadClientinfo(") < policy.find("MSO_RefreshCaches();"),
    "cl_noskins refreshes normal clientinfo before rebuilding explicit MSO caches",
)
require(
    not any("Com_" in line and "—" in line for line in MSO.splitlines()),
    "console diagnostics avoid non-ASCII dash mojibake",
)


# --- cl_noskins is a real three-state choice, never a binary toggle --------
MENUS = ("src/client/ui/q2pro-x.menu2", "src/client/ui/q2pro-x.menu",
         "src/client/ui/q2pro-x-mp.menu2")
for rel in MENUS:
    text = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
    for line in text.splitlines():
        s = line.strip()
        if " cl_noskins" not in s or s.startswith("//") or "cl_demoplayer" in s:
            continue
        require(not s.startswith("toggle "),
                f"{rel}: cl_noskins is a choice widget, so value 2 never renders as ???")
        if s.startswith("pairs "):
            require('"male/grunt + female/athena" 2' in s or ' 2' in s.split('"')[-1] or '" 2' in s,
                    f"{rel}: cl_noskins choice offers mode 2")
            require("--items-ru" in s, f"{rel}: cl_noskins choice has RU labels")
print("GREEN: cl_noskins is a three-state choice in every shipped menu")

INFO = (ROOT / "src/client/q2prox_cvar_info_q2pro.c").read_text(encoding="utf-8",
                                                                errors="replace")
block = INFO.split('{ "cl_noskins",', 1)[1].split("{ \"cl_packetdup\"", 1)[0]
for needle in ("2=male/grunt", "female/athena"):
    require(needle in block,
            f"cl_noskins cvar-info documents mode 2 ({needle})")
print("GREEN: cl_noskins cvar-info lists all three inherited modes")

print("Q2PRO-X mod skin override contract: GREEN")
