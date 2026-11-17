#!/usr/bin/env python3
"""Contract for the Q2PRO-X Menu Settings split and hint controls."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    menu = read("src/client/ui/q2pro-x.menu2")
    menu_mp = read("src/client/ui/q2pro-x-mp.menu2")
    draw = read("src/client/ui/menu.c")
    main_c = read("src/client/main.c")
    info = read("src/client/q2prox_cvar_info_q2prox.c")
    modui = read("src/client/ui/modcfg_presets.c")

    checks = {
        "full menu owns Menu Settings page": "begin g_menu_settings" in menu,
        "MP menu is regenerated with Menu Settings page":
            "begin g_menu_settings" in menu_mp,
        "Menu Settings is a peer of Config & Files":
            "pushmenu g_menu_settings" in menu,
        "bottom hint cvar has default-on global registration":
            'Cvar_Get("cl_q2prox_menu_bottom_hint",      "1"' in main_c,
        "bottom hint toggle is exposed":
            '"Отображать хинт меню"' in menu and
            "cl_q2prox_menu_bottom_hint" in menu,
        "disabled bottom hint releases both layout and draw":
            draw.count("Menu_BottomHintEnabled()") >= 2,
        "hint font is exactly three logical pixels smaller":
            "MENU_STATUS_FONT_REDUCTION 3" in draw,
        "new cvar is documented":
            '"cl_q2prox_menu_bottom_hint"' in info,
        "settings-profile column has an intuitive name":
            '"Профили настроек"' in modui and
            '"Сохранённые настройки"' not in modui,
        "C-built mod-profile actions carry RU and EN hints":
            "mp_add_action_hint" in modui and
            "generic.status_ru" in modui,
    }

    failures = [name for name, ok in checks.items() if not ok]
    for name, ok in checks.items():
        print(("PASS" if ok else "FAIL") + ": " + name)
    if failures:
        print(f"Q2PRO-X menu settings contract: RED ({len(failures)} failures)")
        return 1
    print("Q2PRO-X menu settings contract: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
