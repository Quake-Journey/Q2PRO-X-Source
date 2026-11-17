#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Regression guard for server-to-server reconnect and mod-local settings.

The live failure is:

    remote OpenTDM -> change a CVAR_Q2PROXCFG_LOCAL value -> reconnect

`reconnect` must keep the server-forced gamedir in place until the next
serverdata packet arrives.  Returning to the user's gamedir in the middle of
that transition reloads the whole Q2PRO-X LOCAL config graph and replaces the
live edit with the last saved value.  The defect therefore affects every
mod-local cvar, not only gl_coloredlightmaps.

The production seam is intentionally explicit: network-to-network transitions
use CL_DisconnectServerTransition(), while demo/local-server teardown keeps the
ordinary CL_Disconnect() behaviour and restores the user's gamedir.
"""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/client/main.c").read_text(encoding="utf-8")
PARSE = (ROOT / "src/client/parse.c").read_text(encoding="utf-8")
AUTOPORT = (ROOT / "src/client/net_autoport.c").read_text(encoding="utf-8")
DEMO = (ROOT / "src/client/demo.c").read_text(encoding="utf-8")
SERVER = (ROOT / "src/server/init.c").read_text(encoding="utf-8")
HEADER = (ROOT / "src/client/client.h").read_text(encoding="utf-8")

failures = []


def require(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def function_body(text: str, name: str) -> str:
    match = re.search(r"\b(?:static\s+)?(?:void|bool)\s+" + re.escape(name) +
                      r"\s*\([^)]*\)\s*\{", text)
    if not match:
        return ""
    depth = 1
    pos = match.end()
    while pos < len(text) and depth:
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
        pos += 1
    return text[match.end():pos - 1] if depth == 0 else ""


require("void CL_DisconnectServerTransition(error_type_t type);" in HEADER,
        "client API lacks the explicit server-transition disconnect seam")

internal = function_body(MAIN, "CL_DisconnectInternal")
normal = function_body(MAIN, "CL_Disconnect")
transition = function_body(MAIN, "CL_DisconnectServerTransition")
policy = function_body(MAIN, "CL_ApplyServerGamedirDisconnectPolicy")
fixture_leave = function_body(MAIN, "q2prox_gamedir_fixture_leave_f")
require(bool(internal), "CL_DisconnectInternal is missing")
require("preserve_server_gamedir" in internal,
        "disconnect core does not carry the gamedir-preservation policy")
require("CL_ApplyServerGamedirDisconnectPolicy(preserve_server_gamedir);" in internal,
        "disconnect core bypasses the shared gamedir policy")
require(re.search(r"if\s*\(\s*!preserve_server_gamedir\s*\)\s*\n?\s*CL_RestoreUserGamedir\(\s*\)",
                  policy) is not None,
        "shared policy still restores the user's gamedir during reconnect")
require("CL_DisconnectInternal(type, false);" in normal,
        "ordinary disconnect no longer restores the user's gamedir")
require("CL_DisconnectInternal(type, true);" in transition,
        "server transition does not preserve the current mod-local graph")
require("CL_ApplyServerGamedirDisconnectPolicy(reconnect);" in fixture_leave,
        "runtime fixture bypasses the production gamedir policy")

main_connect = function_body(MAIN, "CL_Connect_f")
typed_connect = function_body(MAIN, "CL_ConnectAddressEx")
connect_server = function_body(MAIN, "CL_ConnectServer")
main_reconnect = function_body(MAIN, "CL_Reconnect_f")
parse_reconnect = function_body(PARSE, "CL_ParseReconnect")
autoprobe_connect = function_body(AUTOPORT, "CL_ConnectAutoport_f")
if not autoprobe_connect:
    # Keep the guard resilient to the private helper's historical spelling.
    matches = re.findall(r"static\s+void\s+(\w+)\s*\([^)]*\)\s*\{", AUTOPORT)
    for candidate in matches:
        body = function_body(AUTOPORT, candidate)
        if "NET_StringToAdr" in body and "CL_Disconnect" in body:
            autoprobe_connect = body
            break

for label, body in (
    ("connect", main_connect + (typed_connect if "CL_ConnectServer" in main_connect and
                               "CL_ConnectAddressEx" in connect_server else "")),
    ("manual reconnect", main_reconnect),
    ("server svc_reconnect", parse_reconnect),
    ("Network God/AutoPort connect", autoprobe_connect +
     (typed_connect if "CL_ConnectServer(Cmd_Argv(1), true)" in autoprobe_connect else "")),
):
    require(bool(body), f"could not locate {label} caller")
    require("CL_DisconnectServerTransition(ERR_RECONNECT);" in body,
            f"{label} still reloads and resets the mod-local config graph")

# ERR_RECONNECT is also used for transitions that are NOT network-to-network.
# They must retain ordinary restore behaviour, otherwise a demo or local server
# can strand the client inside a remote server's forced mod.
require("CL_DisconnectServerTransition" not in DEMO,
        "demo teardown incorrectly preserves a remote server gamedir")
require("CL_Disconnect(ERR_RECONNECT);" in DEMO,
        "demo teardown lost ordinary disconnect semantics")
require("CL_DisconnectServerTransition" not in SERVER,
        "local-server startup incorrectly preserves a remote server gamedir")
require("CL_Disconnect(ERR_RECONNECT);" in SERVER,
        "local-server startup lost ordinary disconnect semantics")
passive = function_body(MAIN, "CL_PassiveConnect_f")
require("CL_DisconnectServerTransition" not in passive and
        "CL_Disconnect(ERR_RECONNECT);" in passive,
        "passive-listen mode must restore the old remote server gamedir")

if failures:
    print("RECONNECT MOD-LOCAL PRESERVATION: RED")
    for failure in failures:
        print(f"  - {failure}")
    sys.exit(1)

print("RECONNECT MOD-LOCAL PRESERVATION: GREEN")
print("  network transitions preserve the live server mod/local graph")
print("  demo and local-server teardown still restore the user's gamedir")
