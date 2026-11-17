#!/usr/bin/env python3
"""Q2PRO-X 1.5 live item timer PO follow-up contract.

Locks the 2026-07-14 runtime corrections around the accepted authorization
layer: automatic pickups must resolve to a real BSP map spawn (never a dropped
item), stock Mega Health uses the health-decay transition, the timer HUD can be
drawn below a translucent menu, and spectator POV changes clear stale timers.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TIMERS_C = ROOT / "src" / "client" / "live_item_timers.c"
TIMERS_H = ROOT / "src" / "client" / "live_item_timers.h"
SCREEN_C = ROOT / "src" / "client" / "screen.c"
CVARINFO_C = ROOT / "src" / "client" / "q2prox_cvar_info_q2prox.c"
MENU = ROOT / "src" / "client" / "ui" / "q2pro-x.menu2"
MENU_MP = ROOT / "src" / "client" / "ui" / "q2pro-x-mp.menu2"

errors: list[str] = []


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="ignore") if path.exists() else ""


def body(text: str, name: str) -> str:
    match = re.search(r"\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", text)
    if not match:
        return ""
    start = match.end() - 1
    depth = 0
    for pos in range(start, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[start:pos + 1]
    return ""


def require(condition: bool, message: str) -> None:
    if condition:
        print(f"GREEN: {message}")
    else:
        print(f"RED: {message}")
        errors.append(message)


def check_map_spawn_only_auto_pickups(timers: str) -> None:
    pickup = body(timers, "lit_on_own_pickup")
    resolver = body(timers, "lit_resolve_own_pickup_spawn")
    require(bool(resolver), "own-pickup has a dedicated trusted BSP-spawn resolver")
    require("lit_ensure_bsp" in resolver and "lit_nearest_runtime_spawn" in resolver,
            "trusted resolver consumes the map BSP spawn catalog")
    require("cl_it_own_touch_radius" in resolver,
            "trusted resolver applies the configured own-pickup radius")
    require("lit_resolve_own_pickup_spawn" in pickup,
            "STAT_PICKUP_STRING path resolves a concrete map spawn")
    require("lit_start_auto(idx, -1)" not in pickup,
            "automatic pickup path cannot create an untrusted class timer")


def check_persistent_weapon_does_not_start_respawn(timers: str) -> None:
    """A weapon that remains at its permanent spawn has no respawn event.

    This covers stock DF_WEAPONS_STAY and mod-specific equivalents without
    trusting that a remote server publishes its rule flags.  The pickup stat
    and current entity snapshot belong to the same parsed frame, so the exact
    permanent spawn must be observed as vacant before an AUTO weapon timer may
    start.  Manual timers remain outside this gate.
    """
    pickup = body(timers, "lit_on_own_pickup")
    occupied = body(timers, "lit_spawn_occupied_in_snapshot")
    require(bool(occupied) and "cl.frame.numEntities" in occupied and
            "lit_nearest_runtime_spawn" in occupied,
            "weapon-stay detection reads the current snapshot at the exact BSP spawn")
    gate = ("lit_items[idx].cat == LIT_CAT_WEAPON" in pickup and
            "lit_spawn_occupied_in_snapshot(spawn_idx)" in pickup)
    require(gate,
            "an occupied permanent weapon spawn suppresses its automatic respawn timer")
    if gate:
        gate_pos = pickup.find("lit_spawn_occupied_in_snapshot(spawn_idx)")
        start_pos = pickup.find("lit_start_auto(idx, spawn_idx)")
        require(gate_pos >= 0 and start_pos >= 0 and gate_pos < start_pos,
                "weapon-stay suppression runs before the automatic timer start")
    require("lit_spawn_occupied_in_snapshot" not in body(timers, "lit_start_manual"),
            "weapon-stay suppression never changes explicit manual timers")


def check_drop_to_floor_spawn_anchors(timers: str) -> None:
    """Lock the cor_ffa_d BFG regression.

    Map item origins are editor identities, not necessarily their runtime
    positions: stock baseq2 drops an item by up to 128 units before linking it.
    On cor_ffa_d the BFG moves from z=320 to roughly z=223, outside the old
    spherical 64-unit matcher.  The client must derive and use the same landed
    anchor while keeping the small horizontal trust radius for dropped items.
    """
    drop = body(timers, "lit_drop_spawn_to_floor")
    runtime_nearest = body(timers, "lit_nearest_runtime_spawn")
    resolver = body(timers, "lit_resolve_own_pickup_spawn")
    parser_start = timers.find("static void lit_parse_bsp")
    parser_end = timers.find("static void lit_ensure_bsp", parser_start)
    parser = timers[parser_start:parser_end] if parser_start >= 0 and parser_end > parser_start else ""

    require("landed_origin" in timers,
            "BSP spawn records keep a separate runtime landed anchor")
    require(bool(drop) and "CM_BoxTrace" in drop and "MASK_SOLID" in drop,
            "runtime anchors use the stock solid-world drop-to-floor trace")
    require("LIT_ITEM_DROP_DISTANCE 128.0f" in timers and
            "LIT_ITEM_HALF_SIZE     15.0f" in timers and
            "LIT_ITEM_DROP_DISTANCE" in drop and "LIT_ITEM_HALF_SIZE" in drop,
            "drop trace mirrors baseq2's 128-unit fall and 30-unit item box")
    require(bool(parser) and "lit_drop_spawn_to_floor" in parser,
            "every parsed permanent map spawn derives its landed anchor")
    require(bool(runtime_nearest) and "landed_origin" in runtime_nearest,
            "snapshot/player matching uses landed anchors instead of editor origins")
    require(bool(resolver) and "lit_nearest_runtime_spawn" in resolver,
            "STAT_PICKUP_STRING trust resolution uses runtime spawn anchors")


def check_dynamic_mega(timers: str, menu: str, menu_mp: str, cvarinfo: str) -> None:
    pickup = body(timers, "lit_on_own_pickup")
    update = body(timers, "lit_update_pending_mega")
    require("lit_arm_pending_mega" in pickup,
            "automatic Mega pickup enters the pending health-decay state")
    require(bool(update) and "STAT_HEALTH" in update,
            "pending Mega reads the current POV health stat")
    health_gate = ("<= LIT_MEGA_HEALTH_TARGET" in update or
                   ("> LIT_MEGA_HEALTH_TARGET" in update and "continue" in update))
    require("LIT_MEGA_MIN_DECAY_MS" in update and health_gate,
            "Mega waits for the stock five-second decay gate and health target")
    require("cl_it_mh_post_decay_s" in update,
            "Mega post-decay respawn delay is configurable")
    for label, text in (("full menu", menu), ("MP menu", menu_mp), ("cvar info", cvarinfo)):
        require("cl_it_mh_post_decay_s" in text, f"{label} documents Mega post-decay delay")


def check_menu_hud(timers: str, timers_h: str, screen: str,
                   menu: str, menu_mp: str, cvarinfo: str) -> None:
    require('Cvar_Get("cl_it_hud_in_menu",' in timers and '"1"' in timers,
            "menu HUD cvar exists and defaults on")
    require("LiveIT_DrawHUDInMenu" in timers and "LiveIT_DrawHUDInMenu" in timers_h,
            "timer module exposes a dedicated menu-layer draw entry")
    call = screen.find("LiveIT_DrawHUDInMenu")
    ui = screen.find("UI_Draw(cls.realtime)")
    require(call >= 0 and ui >= 0 and call < ui,
            "timer menu layer is drawn below the menu so menu alpha still applies")
    for label, text in (("full menu", menu), ("MP menu", menu_mp), ("cvar info", cvarinfo)):
        require("cl_it_hud_in_menu" in text, f"{label} exposes the menu HUD control")


def check_spectator_reset(timers: str, menu: str, menu_mp: str, cvarinfo: str) -> None:
    transition = body(timers, "lit_handle_view_transition")
    require('Cvar_Get("cl_it_reset_on_pov_change",' in timers and '"1"' in timers,
            "spectator POV reset cvar exists and defaults on")
    require(bool(transition) and "STAT_CHASE" in transition and "cl.frame.clientNum" in transition,
            "POV identity supports legacy STAT_CHASE and Q2PRO clientNum")
    require("lit_cancel_all" in transition and "cl_it_reset_on_pov_change" in transition,
            "POV/free-observer transition clears active timers through the setting")
    require("last_pickup_string" in transition and "visible_now" in transition,
            "POV transition resets pickup/world-observation edge state")
    for label, text in (("full menu", menu), ("MP menu", menu_mp), ("cvar info", cvarinfo)):
        require("cl_it_reset_on_pov_change" in text, f"{label} exposes spectator POV reset")


def check_spectator_auto_suppression(timers: str) -> None:
    """A spectator may keep/manual-start timers, but can never auto-start one.

    This locks the real LiveIT_Frame call site that previously let a free-fly
    observer hovering over an item satisfy the own-touch distance test when a
    different player picked that item up.
    """
    spectator = body(timers, "lit_is_spectator")
    frame = body(timers, "LiveIT_Frame")
    require(bool(spectator) and "STAT_SPECTATOR" in spectator and
            "PM_SPECTATOR" in spectator and "info_spectator" in spectator,
            "one spectator predicate covers HUD stat, pmove and userinfo states")
    require("bool spectator = lit_is_spectator();" in frame,
            "LiveIT_Frame evaluates spectator state before automatic observers")

    # the pickup inference of one frame lives in lit_observe_pickups(spectator)
    require("lit_observe_pickups(spectator);" in frame and
            frame.index("bool spectator = lit_is_spectator();") <
            frame.index("lit_observe_pickups(spectator);"),
            "LiveIT_Frame runs the pickup inference with the evaluated spectator state")
    pickups = body(timers, "lit_observe_pickups")
    gate = re.search(r"if\s*\(!spectator\)\s*\{(?P<player>.*?)\}\s*else\s*\{(?P<observer>.*?)\}",
                     pickups, re.S)
    player = gate.group("player") if gate else ""
    observer = gate.group("observer") if gate else ""
    require(bool(gate) and "lit_observe_own_pickup();" in player and
            "lit_observe_world();" in player and
            "lit_update_pending_mega();" in player,
            "all automatic timer observers run only in the non-spectator branch")
    require(bool(gate) and "lit_observe_own_pickup" not in observer and
            "lit_observe_world" not in observer and
            "lit_update_pending_mega" not in observer and
            "last_pickup_string" in observer and "world_rebase" in observer,
            "spectator branch rebases both edge detectors and starts nothing")
    for name in ("lit_start_auto", "lit_start_auto_override", "lit_arm_pending_mega"):
        require("lit_is_spectator()" in body(timers, name),
                f"{name} independently rejects spectator auto-starts")


def menu_block(text: str, name: str) -> str:
    match = re.search(r"^begin\s+" + re.escape(name) + r"\s*$", text, re.M)
    if not match:
        return ""
    end = re.search(r"^end\s*$", text[match.end():], re.M)
    return text[match.start():match.end() + end.end()] if end else ""


def check_weapon_menu_groups(menu: str, menu_mp: str) -> None:
    expected = {
        "q2prox_lit_adv_wpn_heavy": ("rl", "rail", "bfg", "gl"),
        "q2prox_lit_adv_wpn_rapid": ("hb", "cg", "mg"),
        "q2prox_lit_adv_wpn_close": ("sg", "ssg", "hg"),
    }
    for label, text in (("full menu", menu), ("MP menu", menu_mp)):
        parent = menu_block(text, "q2prox_lit_adv_wpn")
        require(bool(parent), f"{label} keeps the weapon settings hub")
        for block_name, item_ids in expected.items():
            require(f"pushmenu {block_name}" in parent,
                    f"{label} weapon hub links {block_name}")
            block = menu_block(text, block_name)
            require(bool(block), f"{label} defines {block_name}")
            for item_id in item_ids:
                for suffix in ("hud", "hud_s", "snd", "snd_s", "color"):
                    cvar = f"cl_it_{item_id}_{suffix}"
                    require(re.search(r"\b" + re.escape(cvar) + r"\b", block) is not None,
                            f"{label} places {cvar} in its weapon group")
        for item_id in sum(expected.values(), ()):
            for suffix in ("hud", "hud_s", "snd", "snd_s", "color"):
                cvar = f"cl_it_{item_id}_{suffix}"
                require(len(re.findall(r"\b" + re.escape(cvar) + r"\b", text)) == 1,
                        f"{label} preserves one {cvar} control")


def main() -> int:
    timers = read(TIMERS_C)
    timers_h = read(TIMERS_H)
    screen = read(SCREEN_C)
    cvarinfo = read(CVARINFO_C)
    menu = read(MENU)
    menu_mp = read(MENU_MP)

    check_map_spawn_only_auto_pickups(timers)
    check_persistent_weapon_does_not_start_respawn(timers)
    check_drop_to_floor_spawn_anchors(timers)
    check_dynamic_mega(timers, menu, menu_mp, cvarinfo)
    check_menu_hud(timers, timers_h, screen, menu, menu_mp, cvarinfo)
    check_spectator_reset(timers, menu, menu_mp, cvarinfo)
    check_spectator_auto_suppression(timers)
    check_weapon_menu_groups(menu, menu_mp)
    require("cl_it_auto_seen" not in timers + timers_h + menu + menu_mp,
            "retired auto-seen behavior remains absent")

    if errors:
        print(f"FAIL: {len(errors)} live timer follow-up contract error(s)")
        return 1
    print("OK: live timer follow-up contract")
    return 0


if __name__ == "__main__":
    sys.exit(main())
