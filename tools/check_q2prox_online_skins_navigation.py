#!/usr/bin/env python3
"""Guard the consolidated Skins & Models route in Online Play Setup."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MENUS = (
    "src/client/ui/q2pro-x.menu2",
    "src/client/ui/q2pro-x-mp.menu2",
)


def block(text: str, name: str) -> str:
    marker = f"begin {name}\n"
    if marker not in text:
        raise ValueError(f"missing menu block: {name}")
    return text.split(marker, 1)[1].split("\nend", 1)[0]


def main() -> int:
    failures: list[str] = []

    for rel in MENUS:
        text = (ROOT / rel).read_text(encoding="utf-8")
        online = block(text, "j_online_setup")
        skins = block(text, "g_skins")

        checks = {
            "one Skins & Models route": online.count("pushmenu g_skins") == 1,
            "no direct Q2PRO-X player-form bypass":
                "pushmenu q2prox_player_identity" not in online,
            "no direct 3D player-form bypass": "pushmenu players" not in online,
            "destination retains Q2PRO-X player form":
                "pushmenu q2prox_player_identity" in skins,
            "destination retains 3D player form": "pushmenu players" in skins,
            "destination retains local skin override":
                "cl_mod_skin_override_others" in skins,
        }
        for label, ok in checks.items():
            print(("PASS" if ok else "FAIL") + f": {rel}: {label}")
            if not ok:
                failures.append(f"{rel}: {label}")

    if failures:
        print(f"Online skins navigation contract: RED ({len(failures)} failures)")
        return 1
    print("Online skins navigation contract: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
