/*
===========================================================================
demo_item_timers.h — Q2PRO-X demo item respawn timer cache

Consumes the `item_state` event stream from MVD_PreScanAnalytics and
maintains a per-entity table of:

  • anchor position    (first-seen world origin)
  • lifecycle events   (visible↔hidden transitions with servertime_ms)
  • respawn interval   (derived from observed hidden→visible cycles)

At render time, callers query DIT_GetItemInfos(servertime_ms) and get
back a snapshot: is the item ready? if waiting, what's the countdown?

Respawn predictions are derived entirely from observed transitions in
the MVD scan — no hardcoded item timers. If no complete cycle has been
observed yet, `countdown_known = false` and no fake countdown is shown.

Public surface consumed by:
  demo_analytics.c   (DIT_Init/Shutdown, DIT_OnScanStart/End, callback)
  entities.c         (DIT_GetItemInfos for world overlay)
  demo_player_overlay.c (DIT_GetItemInfos / DIT_ItemCount for strip)
===========================================================================
*/

#pragma once

#include "shared/shared.h"

/* Max items passed to DIT_GetItemInfos in one call (strip sizing). */
#define DIT_MAX_STRIP  32

/* Client-side item kind (mirrors mvd_item_kind_t in server/server.h). */
typedef enum {
    DIT_KIND_NONE    = 0,
    DIT_KIND_ARMOR   = 1,
    DIT_KIND_HEALTH  = 2,
    DIT_KIND_POWERUP = 3,
    DIT_KIND_WEAPON  = 4,
} dit_item_kind_t;

/* Snapshot of one item's current state, computed for a given servertime. */
typedef struct {
    int            entity_num;
    dit_item_kind_t kind;
    int            subtype;        /* finer-grained category id (dit_subtype_t cast to int) */
    char           model[64];      /* model path fragment (short, for debug) */
    char           model_full[64]; /* full configstring path — use for R_RegisterModel */
    vec3_t         anchor;         /* stable world position */

    bool           is_ready;       /* item is visible / available right now */
    bool           countdown_known;/* false = no prediction available */
    int            countdown_ms;   /* ms until respawn; 0 if ready or unknown */
} dit_item_info_t;

/* Lifecycle ---------------------------------------------------------------- */
void DIT_Init(void);
void DIT_Shutdown(void);

/* Called before each new MVD scan so stale data is dropped. */
void DIT_OnScanStart(void);

/* Called on demo-end edge — clears live-prediction state so stale data
 * from a previous demo isn't shown if the user navigates away. */
void DIT_OnDemoEnd(void);

/* MVD item_state callback — wire directly into mvd_analytics_callbacks_t.
 * `ud` is ignored; the module uses its own static state. */
void DIT_OnItemState(void *ud, const void *ev_opaque);

/* Q2PRO-X synthesis: feed a pickup event so the timer cache can
 * synthesize virtual items for entities the MVD scan never saw
 * because the recorder's PVS didn't cover them.  Pickup events
 * (`STAT_PICKUP_STRING`) are sent per-player and reach .mvd2
 * regardless of PVS, so they fill the gap.
 *
 *   item_text       — STAT_PICKUP_STRING configstring text
 *                     (e.g. "Jacket Armor", "Mega Health").
 *   origin          — player position when the pickup happened.
 *   servertime_ms   — same scale as DIT_OnItemState events.
 *
 * Internally clusters pickups by (classified-subtype, origin
 * within ~96 world units) and computes respawn intervals from
 * inter-pickup gaps.  Items already tracked by a real-entity
 * stream win — synth output is suppressed for any subtype whose
 * cluster falls within radius of a real entity's anchor. */
void DIT_OnPickupSynth(const char *item_text,
                       const vec3_t origin,
                       int servertime_ms);

/* Query -------------------------------------------------------------------- */

/* Fill up to `max_out` entries in `out[]` and set `*count_out` to the
 * number of items found.  All info is computed relative to `servertime_ms`
 * (use cl.servertime during playback).  Returns false if the timer module
 * has no data (scan not run yet). */
bool DIT_GetItemInfos(int servertime_ms,
                      dit_item_info_t *out, int max_out, int *count_out);

/* Number of tracked items (for overlay strip sizing). */
int  DIT_ItemCount(void);
bool DIT_ItemsTruncated(void);

/* Returns true if the given subtype id (from dit_item_info_t.subtype)
 * is enabled per the current per-item category toggles. */
bool DIT_SubtypeEnabled(int subtype);

/* Pause-aware demo time for timer display.  Returns `cl.servertime`
 * while the demo is playing, or the last observed unpaused value
 * while `sv_paused && cl_paused` are set (demo pause) so countdown
 * numbers freeze instead of continuing to tick. */
int DIT_GetDisplayServertime(void);

/* Dump current scan data to console — bound to `demo_item_timers_info`. */
void DIT_PrintInfo(void);

/* Rendering ---------------------------------------------------------------- */

/* Emit beacon particles above waiting item anchors.
 * Called from CL_AddEntities (3D particle phase).
 * No-op when cl_demo_item_timers_world == 0 or no scan data. */
void DIT_AddWorldOverlays(void);

/* Draw projected countdown labels at item positions.
 * Called from screen.c (2D phase, after R_RenderFrame).
 * No-op unless cl_demo_item_timers_world is mode 1 (world only)
 * or mode 3 (both) — strip-only mode 2 does not draw 3D labels. */
void DIT_DrawScreenLabels(int hud_w, int hud_h, int font_pic);

/* Q2PRO-X: resolve final draw colors for one timer subtype.
 *
 *   subtype           - dit_subtype_t (cast from dit_item_info_t.subtype)
 *   alpha             - render alpha [0..255], applied to both outputs
 *   legacy_text_rgba  - caller's pre-adaptive text colour, alpha embedded
 *   legacy_ring_rgba  - caller's pre-adaptive ring colour, alpha embedded
 *   out_text_rgba     - resolved text RGBA (alpha = `alpha`)
 *   out_ring_rgba     - resolved ring RGBA (alpha = `alpha`)
 *
 * Priority per role:
 *   1. cl_demo_item_timers_adaptive_colors != 0 AND subtype maps to
 *      a vis_item_class — pull RGB from VI_GetItemClassColor().
 *   2. Per-item manual cvar parses as a colour — use that.
 *   3. Fall back to the caller-supplied legacy colour.
 *
 * Adaptive mode is render-time only — never rewrites manual cvars.
 * Returns true on success; false leaves outputs untouched. */
bool DIT_GetSubtypeDrawColors(int subtype,
                              uint8_t alpha,
                              uint32_t legacy_text_rgba,
                              uint32_t legacy_ring_rgba,
                              uint32_t *out_text_rgba,
                              uint32_t *out_ring_rgba);
