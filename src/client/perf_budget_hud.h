/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * perf_budget_hud.h — Q2PRO-X 1.5 real-time Performance & Budget HUD
 * (TZ 2026-07-30).
 *
 * A deep module.  Callers ask a small question set — is a burst frame open,
 * draw the widget, route an input event — while the subscription mask, the
 * bounded sample schedule, the immutable published snapshot, the metric
 * registry, localization, layout, edit mode and lifecycle invalidation all stay
 * behind the interface.
 *
 * What this module is NOT:
 *   - it does not invoke or parse `cl_avfx_info` / `cl_avfx_perf_snapshot`;
 *   - it never sets `cl_avfx_perf` or `gl_gpu_timers`;
 *   - it never blocks on the GPU (no glFinish, no synchronous result read);
 *   - it changes no visual quality, no budget, no game/network state;
 *   - it is not an AVFX visual preset setting (it is a global UI preference).
 *
 * Off-state contract (`cl_perf_hud 0`): after one-time cvar registration the
 * per-frame path is one predictable branch.  No clock read, no query issue or
 * harvest, no counter increment, no snapshot build, no string formatting, no
 * draw and no input hit-testing happen for this HUD.  `perf_hud_info` prints
 * the structural counters that make that assertable rather than merely claimed.
 *
 * Interaction model mirrors the accepted LagHax widget (see laghax.h): own
 * alpha and text scale, draggable edit mode, saved X/Y with a -1 auto
 * sentinel, optional pillarbox workspace, gear button opening the settings
 * page, Enter/Escape leaving edit mode.  LagHax itself is not modified.
 */

#pragma once

#include "shared/shared.h"

/* ── Lifecycle ────────────────────────────────────────────────────── */

void PBH_Init(void);            /* register cvars + commands (once, at CL_InitLocal) */

/* Start-of-client-frame tick.  Advances the publication schedule and publishes
 * the renderer subscription for THIS frame, before any AVFX or GL work runs.
 * One branch and an early return while the HUD is off. */
void PBH_FrameBegin(void);

/* Invalidate everything that belongs to a world/connection identity: cancels an
 * open burst and drops published values.  User layout and settings survive. */
void PBH_Invalidate(const char *reason);

/* ── AVFX CPU burst latch ─────────────────────────────────────────── */

/* True only on a frame that belongs to the current bounded CPU sample burst.
 * Called from the ONE place in avfx.c that latches per-frame timing state, so
 * the flag cannot change mid-frame.  `out_burst_id` receives the identity the
 * samples must be stamped with; it is left untouched when the return is false. */
bool PBH_AvfxBurstFrame(uint32_t *out_burst_id);

/* ── Draw ─────────────────────────────────────────────────────────── */

/* True only when the widget is allowed to draw right now.  All other entry
 * points degrade gracefully, so callers need no pre-check in hot paths. */
bool PBH_IsActive(void);

/* Text-size multiplier, reciprocal like LH_GetScale()/OTH_GetScale(): a bigger
 * user scale means a smaller logical workspace, which is what enlarges glyphs. */
float PBH_GetScale(void);

/* Draw with HUD-logical pixel extents of the active 2D workspace (same contract
 * as SCR_DrawLaghax / OTH_Draw).  Publishes a new immutable snapshot when one is
 * due, then renders the cached snapshot. */
void PBH_Draw(int hud_w, int hud_h, qhandle_t font_pic);

/* ── Position / edit mode (LagHax-shaped public API) ──────────────── */

bool PBH_GetHudPosition(int *x, int *y);
void PBH_SetHudPosition(int x, int y);
void PBH_ResetHudPosition(void);

bool PBH_IsHudWorkspaceFull(void);

bool PBH_HudEditActive(void);
void PBH_HudEditToggle(void);

bool PBH_HudKeyEvent(int key, bool down);
void PBH_HudMouseEvent(int mx, int my);
bool PBH_HudHandleClick(void);

bool PBH_HudContainsWindowPoint(int mx, int my);

/* ── Compatibility aliases used by avfx.c ─────────────────────────── */

/* avfx.c latches the burst flag through this name so the AVFX side reads as a
 * question about the HUD rather than about a module prefix. */
static inline bool CL_PerfHud_AvfxBurstFrame(uint32_t *out_burst_id)
{
    return PBH_AvfxBurstFrame(out_burst_id);
}
