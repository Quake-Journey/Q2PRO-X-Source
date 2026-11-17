/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

#include "common/net/net.h"

// if this is changed, Q2PRO protocol version must be changed too!
typedef enum {
    ss_dead,            // no map loaded
    ss_loading,         // spawning level edicts
    ss_game,            // actively running
    ss_pic,             // showing static picture
    ss_broadcast,       // running MVD client
    ss_cinematic,       // playing a cinematic
    ss_demo = -1,       // hack for demomap command, not a real server state
} server_state_t;

#if USE_ICMP
void SV_ErrorEvent(const netadr_t *from, int ee_errno, int ee_info);
#endif
void SV_Init(void);
void SV_Shutdown(const char *finalmsg, error_type_t type);
unsigned SV_Frame(unsigned msec);
#if USE_SYSCON
void SV_SetConsoleTitle(void);
#endif
//void SV_ConsoleOutput(const char *msg);
void SV_RestartFilesystem(void);

#if USE_MVD_CLIENT && USE_CLIENT
bool MVD_GetDemoStatus(float *progress, bool *paused, int *framenum);
/* Q2PRO-X: "is any MVD demo playing" — looser than
 * MVD_GetDemoStatus (ignores demosize). See mvd/client.c. */
bool MVD_IsDemoPlaying(void);
/* Q2PRO-X 2026-04-26: read-only "is the local MVD demo currently
 * paused via Space (mvd->state == MVD_WAITING)?". Used by the
 * client-side audio-pause aggregator so Space-pause and ESC-pause
 * compose correctly via OR rather than fighting each other. */
bool MVD_IsDemoPaused(void);
/* Q2PRO-X: any MVD channel that is NOT a local demo playback?
 * Used by SV_RunGameFrame's pause gate so local .mvd2 demos can
 * pause normally on menu open while live broadcasts still veto
 * pause. */
bool MVD_HasNonDemoChannel(void);

/* Q2PRO-X Patch 3 thin helpers for the modern demo player /
 * auto-director surface. Each is a small, read-only or
 * command-emitting shim so the overlay does not have to know
 * about mvd_client_t / gtv internals. See mvd/client.c. */

/* Fill `names` with up to `max` in-game player names from the
 * locally-active MVD channel. Returns the count actually
 * written. Skips the observer slot and any empty / inactive
 * slots. Names come straight from `mvd_player_t.name`. */
int         MVD_GetPlayerList(char names[][16], int max);

/* Return the current chase target's name for the local
 * observer, or NULL when not chasing / no active channel. The
 * returned pointer is owned by the MVD subsystem and is valid
 * until the next call. */
const char *MVD_GetChaseTarget(void);

/* Request the local observer chase the player with the given
 * name. Routes through the standard MVD command path so every
 * MVD playback mode that already honours `chase <name>` keeps
 * honouring it. No-op when no local channel is active. */
void        MVD_SetChaseTarget(const char *name);

/* Return the file path of the demo currently playing on the
 * locally-active GTV, or NULL. Used by the auto-director to
 * pre-scan frag events from the same file. */
const char *MVD_GetCurrentDemoPath(void);

/* Q2PRO-X Patch 3b — director modes. Return the requested stat
 * slot for the MVD player whose raw name matches `name`. Use
 * cases:
 *   - STAT_FRAGS        → leader mode
 *   - STAT_TIMER_ICON   → quad / penta mode (resolves to an image
 *                         configstring index on the client)
 * Returns 0 when no such player is active — caller should treat 0
 * as "no information", not as a valid value for either stat. */
int         MVD_GetPlayerStat(const char *name, int stat_index);

/* Return the configstring name of the image referenced by the
 * given player's STAT_TIMER_ICON (via `mvd->configstrings`). The
 * director needs the string form so it can substring-match "quad"
 * / "invulner" / "pent" without hardcoding image indices. Returns
 * NULL when no player matches or no timer icon is active. Result
 * is owned by the MVD subsystem and valid until the next call. */
const char *MVD_GetPlayerTimerIconName(const char *name);

/* Q2PRO-X Patch-3b R2: pre-scan an MVD demo file on disk and
 * deliver every STAT_FRAGS event (fragger name + servertime)
 * via `cb` before the demo starts playing. Lets the `next frag`
 * director mode commit POV switches `lead_sec` seconds BEFORE
 * the wire event, since the full timeline is known upfront.
 *
 * Implementation uses a throwaway scratch `mvd_t` flagged
 * `scan_only` so MVD_ChangeLevel / the live broadcast server
 * are untouched — safe to call while another MVD is playing.
 * `path` is a demo filename relative to the quake path (same
 * form as `MVD_GetCurrentDemoPath` returns). Returns the number
 * of events delivered, or -1 on open / format / read error. */
typedef void (*mvd_prescan_frag_cb_t)(void *ud,
                                      int servertime_ms,
                                      const char *raw_name);
int MVD_PreScanFrags(const char *path,
                     mvd_prescan_frag_cb_t cb,
                     void *ud);

/* Q2PRO-X demo analytics pre-scan (heatmap feature).
 *
 * Same scratch-parser pattern as MVD_PreScanFrags — walks an MVD
 * file off disk without touching the live broadcast / channel
 * lists, and emits three event streams:
 *
 *   - `player_sample`: coarse player-position samples every
 *     `sample_ms` (snapped to frame-time). Origins are in world
 *     units (pmove.origin * 0.125f).
 *   - `frag_event`: full frag payload (killer + victim slots,
 *     names, and positions at obituary time). Uses the same
 *     shared obituary-text matcher next-frag uses, so the two
 *     stay in step.
 *   - `pickup_event`: fires when a slot's STAT_PICKUP_STRING or
 *     STAT_PICKUP_ICON transitions to a new non-zero value.
 *     Debounced per slot (same string+icon+1s skips duplicates).
 *
 * All callbacks receive `ud` as the first arg. Any may be NULL
 * to opt out of that stream. `sample_ms` clamps to [50, 5000].
 * Returns the number of events delivered across all streams, or
 * -1 on open / format / read error. Callers must treat returned
 * pointer contents as valid only for the duration of the
 * callback. */
typedef struct {
    int    servertime_ms;
    int    slot;
    char   name[16];         // matches mvd_player_t.name
    vec3_t origin;           // world units
} mvd_analytics_player_sample_t;

typedef struct {
    int    servertime_ms;
    int    killer_slot;
    int    victim_slot;
    char   killer[16];
    char   victim[16];
    vec3_t killer_origin;
    vec3_t victim_origin;
} mvd_analytics_frag_event_t;

typedef struct {
    int    servertime_ms;
    int    slot;
    char   player[16];
    char   item[MAX_QPATH];   // from STAT_PICKUP_STRING configstring
    int    pickup_string_index;
    int    pickup_icon_index;
    /* Resolved icon configstring text (e.g. `i_bodyarmor`, `p_quad`,
     * `w_rlauncher`, `i_health`).  Empty when the demo's `cs_icon` is
     * 0, out of range, or the configstring slot is empty.  Used by
     * client-side analytics to classify pickups for adaptive
     * colouring without reaching back into MVD internals. */
    char   icon[MAX_QPATH];
    vec3_t origin;
    /* True when this event marks a NEW pickup (STAT_PICKUP_STRING
     * just transitioned). False on the per-second "refire" replays
     * the pre-scan emits while the same string keeps showing in the
     * player's HUD — useful for heatmap-style coverage but those
     * refire events carry the player's CURRENT position, not the
     * pickup point, so spawn-point clustering must ignore them. */
    bool   is_initial;
} mvd_analytics_pickup_event_t;

/* Classification of important respawnable item entities. */
typedef enum {
    MVD_ITEM_KIND_NONE    = 0,  // not a tracked item (skip)
    MVD_ITEM_KIND_ARMOR   = 1,  // any armor (shard, combat, body)
    MVD_ITEM_KIND_HEALTH  = 2,  // mega health (25+ health balls tracked separately)
    MVD_ITEM_KIND_POWERUP = 3,  // quad, invulnerability, enviro, etc.
    MVD_ITEM_KIND_WEAPON  = 4,  // RL, BFG, rail
} mvd_item_kind_t;

/* Emitted when an important item entity transitions between visible
 * (present in world, has a model) and hidden (picked up / removed).
 * `visible = true`  → item just appeared / respawned.
 * `visible = false` → item was taken / removed.
 * Callers must NOT cache the pointer beyond the callback. */
typedef struct {
    int             servertime_ms;
    int             entity_num;     // 1-based edict index in the demo
    mvd_item_kind_t kind;
    char            model[MAX_QPATH]; // model configstring path
    vec3_t          origin;         // last known world-space position
    bool            visible;
} mvd_analytics_item_state_t;

/* Scan summary: distinct model strings the scratch parser saw render
 * but the server-side item classifier returned NONE for. Fired once
 * at the end of a successful pre-scan, before MVD_PreScanAnalytics
 * returns. `paths` is owned by the caller (mvd/client.c) and only
 * valid for the duration of the callback. May be NULL; the callback
 * itself is also optional. Used by the demo-analytics module to
 * print a debug-level "unknown items seen" dump that lets us verify
 * whether a missing tracked item is a classifier gap or a data gap. */
typedef struct {
    int    count;
    const char *const *paths;   // count strings, MAX_QPATH each
} mvd_analytics_scan_summary_t;

typedef struct {
    void (*player_sample)(void *ud, const mvd_analytics_player_sample_t *s);
    void (*frag_event)  (void *ud, const mvd_analytics_frag_event_t   *e);
    void (*pickup_event)(void *ud, const mvd_analytics_pickup_event_t *e);
    /* May be NULL — caller opts out of item lifecycle stream. */
    void (*item_state)  (void *ud, const mvd_analytics_item_state_t   *e);
    /* May be NULL — caller opts out of the unknown-paths dump. */
    void (*scan_summary)(void *ud, const mvd_analytics_scan_summary_t *s);
} mvd_analytics_callbacks_t;

int MVD_PreScanAnalytics(const char *path,
                         int sample_ms,
                         const mvd_analytics_callbacks_t *cb,
                         void *ud);
#else
#define MVD_GetDemoStatus(progress, paused, framenum)   false
#define MVD_IsDemoPlaying()                             false
#define MVD_IsDemoPaused()                              false
#define MVD_HasNonDemoChannel()                         false
#define MVD_GetPlayerList(names, max)                   0
#define MVD_GetChaseTarget()                            NULL
#define MVD_SetChaseTarget(name)                        ((void)0)
#define MVD_GetCurrentDemoPath()                        NULL
#define MVD_GetPlayerStat(name, stat_index)             0
#define MVD_GetPlayerTimerIconName(name)                NULL
#define MVD_PreScanFrags(path, cb, ud)                  0
#define MVD_PreScanAnalytics(path, sample_ms, cb, ud)   0
#endif

#if USE_SAVEGAMES
char *SV_GetSaveInfo(const char *dir);
#else
#define SV_GetSaveInfo(dir) NULL
#endif
