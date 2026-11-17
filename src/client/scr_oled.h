/*
Q2PRO-X OLED protection — tiny activity notification interface.

Callers (keys.c, windows/client.c) notify the screen layer when a real user
input event occurs so the idle full-screen dim timer can stay accurate.
Implementation lives in screen.c.

Internal cursor warps must NOT go through this — see the warp-ignore logic
in windows/client.c.
*/

#pragma once

#include <stdbool.h>

void SCR_NotifyUserActivity(void);

// Q2PRO-X OLED follow-up: read-only query for whether the mouse cursor
// should be suppressed right now because idle dim is actively pulsing.
// `true` only while the idle state machine is in PULSING_DOWN/PULSING_UP
// — the cursor becomes visible again the moment real user activity
// transitions the state machine to RESTORING (not when the overlay
// alpha hits zero), so the user never sees a static cursor dot against
// a darkened screen and never waits for the fade to restore a click.
bool SCR_OledCursorSuppressed(void);

// Q2PRO-X OLED follow-up: runtime alpha multiplier for the UI alpha
// protection subfeature. Returns 1.0 when the subfeature is disabled
// (pure passthrough). Consumers use this to scale their top-level widget
// alpha so the whole widget gently breathes in sync with the cycle.
// Intended for HUD-like overlays — draw HUD items, the laghax HUD, and
// the server browser — not for the menu system / mod overlay / console.
float SCR_OledGetUiAlpha(void);

// Q2PRO-X OLED Round 4c: returns true when the idle dim state machine is
// actively dimming the framebuffer (i.e., the idle phase is one of
// PULSING_DOWN / HOLD_DARK / PULSING_UP). Used by the refresh layer to
// suppress all post-processing effects — bloom composite, colour grading,
// sharpen, waterwarp, polyblend/damage tint — that would otherwise lift
// "black" above zero emission on OLED displays during the dim pulse.
// Returns false during INACTIVE, WAITING, and RESTORING so user-facing
// visuals are completely unchanged outside the actual dim window, and
// full post-processing is automatically restored the instant user
// activity transitions the state machine to RESTORING. Mode-agnostic —
// works in exclusive fullscreen, desktop fullscreen, and windowed mode.
bool SCR_OledIsIdleDimActive(void);
