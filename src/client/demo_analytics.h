/*
===========================================================================
demo_analytics.h — Q2PRO-X demo analytics / heatmap

Client-side module that collects player-traffic, frag-zone, and
item-pickup data during demo playback and renders it as a HUD
overview panel (and optional in-world particles). MVD2 is the
full-fidelity source via a dedicated pre-scan API; DM2 is honest
POV/live-only fallback.

Public surface is consumed by:
  - main.c            (lifecycle: DA_Init / DA_Shutdown)
  - demo_player_overlay.c (per-frame: DA_OnDemoFrame,
                           DA_OnDemoEnd; popover helpers)
  - screen.c          (DA_DrawOverview)
  - entities.c        (DA_AddWorldOverlays)

The module owns all `cl_demo_analytics_*` cvars and does not leak
its state into other modules — keep calls idempotent where the
analytics feature is disabled.
===========================================================================
*/

#pragma once

#include "shared/shared.h"

/* Lifecycle. */
void DA_Init(void);
void DA_Shutdown(void);

/* Per-frame hooks from demo player overlay.
 * `is_mvd` is true for MVD broadcast-server playback (.mvd2),
 * false for direct .dm2 cls.demo.playback. `mvd_path` is the
 * current demo's full filesystem path when `is_mvd` is true;
 * NULL otherwise. Safe to call every frame — the module
 * latches on path changes and ignores redundant invocations. */
void DA_OnDemoFrame(bool is_mvd, const char *mvd_path);

/* Called on the playback-ended edge from DP_Draw. Clears
 * session-scoped live state (DM2 POV samples, current-demo
 * cache key). Does NOT drop the cached MVD scan so repeated
 * playback of the same path doesn't re-scan. */
void DA_OnDemoEnd(void);

/* Central per-frame tick for analytics + item-timer backend
 * scan/cleanup.  Called from CL_Frame regardless of demo-player
 * overlay visibility, so `cl_demoplayer_overlay 0` does NOT
 * disable the backend.  Internally:
 *   - MVD playback: triggers the path-latched one-shot scan
 *   - DM2 playback: ticks the live-POV sampler
 *   - no demo:      fires the playback-ended cleanup once on edge
 * Safe to call every frame — fully idempotent. */
void DA_TickDemoPlayback(void);

/* In-world particle overlay pass. Called from CL_AddEntities
 * after CL_AddParticles. Bounded by `cl_demo_analytics_draw_max_*`
 * cvars; no-op when style == overview or mode == off. */
void DA_AddWorldOverlays(void);

/* HUD overview panel. Called from screen.c after DP_Draw.
 * `font_pic` is the font image handle used for label text.
 * No-op when mode == off or no demo playing. */
void DA_DrawOverview(int hud_w, int hud_h, int font_pic);

/* Small helpers used by the in-player popover in
 * demo_player_overlay.c. Kept here rather than exposing cvar
 * pointers directly so the overlay doesn't need to know the
 * internal cvar names. */
const char *DA_ModeLabel(void);    /* short UI label: "off"/"traffic"/... */
const char *DA_StatusLabel(void);  /* e.g. "mvd: 12345 samples" or "dm2 POV only" */
void        DA_SetMode(int mode);
void        DA_CycleMode(void);
int         DA_Mode(void);
bool        DA_IsPopupRelevant(void); /* true while a demo is playing */
