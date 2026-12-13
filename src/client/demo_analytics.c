/*
===========================================================================
demo_analytics.c — Q2PRO-X demo analytics / heatmap

Client module: owns `cl_demo_analytics_*` cvars, drives MVD pre-scan
(one-shot per path) for full-fidelity data, collects DM2 live POV
samples as honest limited fallback, renders the HUD overview panel.

Layers:
  - traffic   — sampled player positions binned into map cells
  - frags     — obituary events with victim position
  - pickups   — STAT_PICKUP_STRING / STAT_PICKUP_ICON transitions

Storage is bounded (caps per TZ); truncation is surfaced via
`DA_StatusLabel()` and `demo_analytics_info`.

Rendering is a 2D HUD panel (R_DrawFill32 + R_DrawString);
in-world particles land in Patch 4.
===========================================================================
*/

#include "client.h"
#include "arena_hud.h"
#include "demo_analytics.h"
#include "demo_item_timers.h"
#include "interface_font.h"
#include "vis_items.h"
#include "refresh/refresh.h"
#include <float.h>

/* Mode + style enums — values must match TZ-locked cvar encoding. */
typedef enum {
    DA_MODE_OFF     = 0,
    DA_MODE_TRAFFIC = 1,
    DA_MODE_FRAGS   = 2,
    DA_MODE_PICKUPS = 3,
    DA_MODE_ALL     = 4,
} da_mode_t;
#define DA_MODE_FIRST   DA_MODE_OFF
#define DA_MODE_LAST    DA_MODE_ALL

typedef enum {
    DA_STYLE_OVERVIEW = 0,
    DA_STYLE_WORLD    = 1,
    DA_STYLE_BOTH     = 2,
} da_style_t;

typedef enum {
    DA_TIMESCOPE_FULL    = 0,
    DA_TIMESCOPE_ELAPSED = 1,
    DA_TIMESCOPE_WINDOW  = 2,
} da_timescope_t;

typedef enum {
    DA_SRC_NONE       = 0,
    DA_SRC_MVD_FULL   = 1,
    DA_SRC_MVD_FAIL   = 2,
    DA_SRC_DM2_LIVE   = 3,
} da_source_t;

/* ---- storage caps (TZ-locked) --------------------------------------- */

#define DA_MAX_SAMPLES     250000
#define DA_MAX_FRAGS       16384
#define DA_MAX_PICKUPS     32768
#define DA_MAX_CELLS       5000

typedef struct { int t; int slot; vec3_t origin; } da_sample_t;
typedef struct {
    int    t;
    int    killer_slot, victim_slot;
    char   killer[16], victim[16];
    vec3_t k_origin, v_origin;
} da_frag_t;
typedef struct {
    int    t;
    int    slot;
    vec3_t origin;
    char   player[16];
    char   item[64];
    /* Q2PRO-X adaptive analytics colouring — populated at scan time
     * from the resolved pickup icon (and Mega Health text fallback).
     * has_vis_class=false means "fall back to cl_demo_analytics_pickup_color". */
    bool             has_vis_class;
    vis_item_class_t vis_class;
} da_pickup_t;

typedef struct { int ix, iy; float weight; vec3_t avg_origin; } da_cell_t;

/* ---- cvars ---------------------------------------------------------- */

static cvar_t *cl_demo_analytics_mode;
static cvar_t *cl_demo_analytics_style;
static cvar_t *cl_demo_analytics_time_scope;
static cvar_t *cl_demo_analytics_window_sec;
static cvar_t *cl_demo_analytics_mvd_autoscan;
static cvar_t *cl_demo_analytics_dm2_mode;
static cvar_t *cl_demo_analytics_sample_ms;
static cvar_t *cl_demo_analytics_cell_size;
static cvar_t *cl_demo_analytics_draw_max_cells;
static cvar_t *cl_demo_analytics_draw_max_events;
static cvar_t *cl_demo_analytics_overview_alpha;
static cvar_t *cl_demo_analytics_world_alpha;
static cvar_t *cl_demo_analytics_world_scale;
static cvar_t *cl_demo_analytics_world_lifetime_sec;
static cvar_t *cl_demo_analytics_trail_stride;
static cvar_t *cl_demo_analytics_trail_lines;
static cvar_t *cl_demo_analytics_trail_line_color;
/* Trail feet-height + outline polish (Patch 1 follow-up). */
static cvar_t *cl_demo_analytics_trail_height_mode;   /* 0=origin, 1=feet (default) */
static cvar_t *cl_demo_analytics_trail_feet_z;
static cvar_t *cl_demo_analytics_trail_hover_z;
static cvar_t *cl_demo_analytics_trail_outline;
static cvar_t *cl_demo_analytics_trail_outline_color;
static cvar_t *cl_demo_analytics_trail_outline_alpha;
static cvar_t *cl_demo_analytics_trail_outline_scale;
static cvar_t *cl_demo_analytics_show_legend;
static cvar_t *cl_demo_analytics_traffic_low_color;
static cvar_t *cl_demo_analytics_traffic_high_color;
static cvar_t *cl_demo_analytics_frag_color;
static cvar_t *cl_demo_analytics_pickup_color;
/* Q2PRO-X: when set, recognized item pickup dots in world-mode use
 * the vis_items highlight palette instead of cl_demo_analytics_pickup_color.
 * Off by default. Manual cvar is never reset by adaptive mode. */
static cvar_t *cl_demo_analytics_world_adaptive_colors;
static cvar_t *cl_demo_analytics_debug;

/* ---- state ---------------------------------------------------------- */

static struct {
    da_source_t source;
    char        path[MAX_OSPATH];

    da_sample_t *samples;
    int          samples_count;
    bool         samples_truncated;

    da_frag_t   *frags;
    int          frags_count;
    bool         frags_truncated;

    da_pickup_t *pickups;
    int          pickups_count;
    bool         pickups_truncated;

    da_cell_t   *cells;
    int          cells_count;
    bool         cells_dirty;

    /* World bounds of included (filtered) samples/events. */
    vec3_t       world_min;
    vec3_t       world_max;

    /* Cvar state captured on the last rebuild — if anything drifts,
     * dirty flag fires on next draw. */
    int          rebuild_mode;
    int          rebuild_cell_size;
    int          rebuild_time_scope;
    int          rebuild_window_sec;
    int          rebuild_window_center_ms;

    /* DM2 live POV collection. */
    int          dm2_last_sample_ms;
} s;

/* ---- helpers -------------------------------------------------------- */

static const char *da_mode_label_for(int m)
{
    switch (m) {
    case DA_MODE_OFF:     return "off";
    case DA_MODE_TRAFFIC: return "traffic";
    case DA_MODE_FRAGS:   return "frags";
    case DA_MODE_PICKUPS: return "pickups";
    case DA_MODE_ALL:     return "all";
    }
    return "?";
}

static const char *da_source_label(void)
{
    switch (s.source) {
    case DA_SRC_NONE:     return "no demo";
    case DA_SRC_MVD_FULL: return "mvd full";
    case DA_SRC_MVD_FAIL: return "mvd unavailable";
    case DA_SRC_DM2_LIVE: return "dm2 POV only";
    }
    return "?";
}

static int da_mode_clamped(void)
{
    if (!cl_demo_analytics_mode) return DA_MODE_OFF;
    int v = cl_demo_analytics_mode->integer;
    if (v < DA_MODE_FIRST) return DA_MODE_OFF;
    if (v > DA_MODE_LAST)  return DA_MODE_ALL;
    return v;
}

static int da_style_clamped(void)
{
    if (!cl_demo_analytics_style) return DA_STYLE_OVERVIEW;
    int v = cl_demo_analytics_style->integer;
    if (v < DA_STYLE_OVERVIEW) return DA_STYLE_OVERVIEW;
    if (v > DA_STYLE_BOTH)     return DA_STYLE_BOTH;
    return v;
}

static void da_storage_clear(void)
{
    s.samples_count = 0;
    s.frags_count   = 0;
    s.pickups_count = 0;
    s.cells_count   = 0;
    s.samples_truncated = false;
    s.frags_truncated   = false;
    s.pickups_truncated = false;
    s.cells_dirty = true;
    VectorSet(s.world_min,  FLT_MAX,  FLT_MAX,  FLT_MAX);
    VectorSet(s.world_max, -FLT_MAX, -FLT_MAX, -FLT_MAX);
    s.dm2_last_sample_ms = INT_MIN / 2;
}

static void da_reset_all(void)
{
    da_storage_clear();
    s.source = DA_SRC_NONE;
    s.path[0] = 0;
}

/* ---- scan callbacks (MVD full scan) --------------------------------- */

#include "server/server.h"

static void da_mvd_player_sample_cb(void *ud, const mvd_analytics_player_sample_t *ps)
{
    (void)ud;
    if (s.samples_count >= DA_MAX_SAMPLES) {
        s.samples_truncated = true;
        return;
    }
    da_sample_t *d = &s.samples[s.samples_count++];
    d->t    = ps->servertime_ms;
    d->slot = ps->slot;
    VectorCopy(ps->origin, d->origin);
}

static void da_mvd_frag_cb(void *ud, const mvd_analytics_frag_event_t *fe)
{
    (void)ud;
    if (s.frags_count >= DA_MAX_FRAGS) {
        s.frags_truncated = true;
        return;
    }
    da_frag_t *d = &s.frags[s.frags_count++];
    d->t           = fe->servertime_ms;
    d->killer_slot = fe->killer_slot;
    d->victim_slot = fe->victim_slot;
    Q_strlcpy(d->killer, fe->killer, sizeof(d->killer));
    Q_strlcpy(d->victim, fe->victim, sizeof(d->victim));
    VectorCopy(fe->killer_origin, d->k_origin);
    VectorCopy(fe->victim_origin, d->v_origin);
}

/* Classify a pickup event for adaptive colouring. Tries the resolved
 * icon string first (most reliable; matches engine-canonical icon
 * names like `i_bodyarmor` / `p_quad` / `w_rlauncher` / `i_health`).
 * Falls back to the pickup item text (`STAT_PICKUP_STRING` resolved)
 * for mods that emit only the string without setting STAT_PICKUP_ICON.
 * Returns false for unknown / ambiguous; caller falls back to
 * `cl_demo_analytics_pickup_color`. */
static bool da_classify_pickup(const mvd_analytics_pickup_event_t *pe,
                               vis_item_class_t *out_class)
{
    if (!pe || !out_class) return false;
    const char *icon = pe->icon;

    if (icon && icon[0]) {
        /* Armor — by canonical icon name */
        if (Q_stricmp(icon, "i_jacketarmor") == 0) { *out_class = VI_ARMOR_JACKET; return true; }
        if (Q_stricmp(icon, "i_combatarmor") == 0) { *out_class = VI_ARMOR_COMBAT; return true; }
        if (Q_stricmp(icon, "i_bodyarmor")   == 0) { *out_class = VI_ARMOR_BODY;   return true; }
        if (Q_stricmp(icon, "i_powerscreen") == 0) { *out_class = VI_ARMOR_SCREEN; return true; }
        if (Q_stricmp(icon, "i_powershield") == 0) { *out_class = VI_ARMOR_SHIELD; return true; }
        /* Q2PRO-X 2026-05-01 — new dedicated armor shard icon
         * (was sharing `i_jacketarmor` previously, which made
         * shard pickups misclassify as jacket armor). */
        if (Q_stricmp(icon, "i_armorshard")  == 0) { *out_class = VI_ARMOR_SHARD;  return true; }

        /* Powerups — generic class. */
        if (Q_stricmp(icon, "p_quad")             == 0 ||
            Q_stricmp(icon, "p_invulnerability")  == 0 ||
            Q_stricmp(icon, "p_silencer")         == 0 ||
            Q_stricmp(icon, "p_rebreather")       == 0 ||
            Q_stricmp(icon, "p_envirosuit")       == 0 ||
            Q_stricmp(icon, "p_adrenaline")       == 0) {
            *out_class = VI_POWERUP;
            return true;
        }

        /* Weapons — specific classes for adaptive mapping. */
        if (Q_stricmp(icon, "w_rlauncher") == 0) { *out_class = VI_WEAPON_ROCKET;   return true; }
        if (Q_stricmp(icon, "w_bfg")       == 0) { *out_class = VI_WEAPON_BFG;      return true; }
        if (Q_stricmp(icon, "w_railgun")   == 0) { *out_class = VI_WEAPON_RAILGUN;  return true; }

        /* i_health is generic — only treat as Mega Health when item
         * text indicates it. */
        if (Q_stricmp(icon, "i_health") == 0) {
            if (pe->item[0] && Q_stristr(pe->item, "Mega")) {
                *out_class = VI_HEALTH_MEGA;
                return true;
            }
            /* Fall through to text check — small / medium / large
             * health may still match by name on some mods. */
        }
        /* Q2PRO-X 2026-05-01 — new dedicated health subtype icons
         * from the @Bi_oKey beta-review fix.  Per-classname item
         * entries in g_items.c carry these icons so the HUD
         * distinguishes stimpack / +10 / +25 / mega visually. */
        if (Q_stricmp(icon, "i_smallhealth") == 0) { *out_class = VI_HEALTH_SMALL;  return true; }
        if (Q_stricmp(icon, "i_largehealth") == 0) { *out_class = VI_HEALTH_LARGE;  return true; }
        if (Q_stricmp(icon, "i_megahealth")  == 0) { *out_class = VI_HEALTH_MEGA;   return true; }
    }

    /* Item text fallback — many mods set STAT_PICKUP_STRING without
     * STAT_PICKUP_ICON, leaving icon empty.  Match canonical baseq2
     * pickup names case-insensitively.  Order: most-specific first
     * (Mega Health before generic Health, Power Shield before generic). */
    const char *t = pe->item;
    if (t && t[0]) {
        if (Q_stristr(t, "Mega Health"))      { *out_class = VI_HEALTH_MEGA;    return true; }
        if (Q_stristr(t, "Power Screen"))     { *out_class = VI_ARMOR_SCREEN;   return true; }
        if (Q_stristr(t, "Power Shield"))     { *out_class = VI_ARMOR_SHIELD;   return true; }
        if (Q_stristr(t, "Jacket Armor"))     { *out_class = VI_ARMOR_JACKET;   return true; }
        if (Q_stristr(t, "Combat Armor"))     { *out_class = VI_ARMOR_COMBAT;   return true; }
        if (Q_stristr(t, "Body Armor"))       { *out_class = VI_ARMOR_BODY;     return true; }
        if (Q_stristr(t, "Quad"))             { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Invulnerability"))  { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Silencer"))         { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Rebreather"))       { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Environment Suit")) { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Adrenaline"))       { *out_class = VI_POWERUP;        return true; }
        if (Q_stristr(t, "Rocket Launcher"))  { *out_class = VI_WEAPON_ROCKET;  return true; }
        if (Q_stristr(t, "Railgun"))          { *out_class = VI_WEAPON_RAILGUN; return true; }
        if (Q_stristr(t, "BFG"))              { *out_class = VI_WEAPON_BFG;     return true; }
        /* Other baseq2 weapons — visibility classes exist; off the
         * approved-track-set list but giving them adaptive colour
         * is harmless and uniform with the rest. */
        if (Q_stristr(t, "Shotgun") && Q_stristr(t, "Super"))
                                              { *out_class = VI_WEAPON_SSHOTGUN;return true; }
        if (Q_stristr(t, "Shotgun"))          { *out_class = VI_WEAPON_SHOTGUN; return true; }
        if (Q_stristr(t, "Machinegun"))       { *out_class = VI_WEAPON_MACHINEGUN; return true; }
        if (Q_stristr(t, "Chaingun"))         { *out_class = VI_WEAPON_CHAINGUN; return true; }
        if (Q_stristr(t, "Grenade Launcher")) { *out_class = VI_WEAPON_GRENADE; return true; }
        if (Q_stristr(t, "HyperBlaster") ||
            Q_stristr(t, "Hyperblaster"))     { *out_class = VI_WEAPON_HYPERBLASTER; return true; }
        /* Health (small/medium/large stims, but not Mega which was
         * caught above) and ammo / armor shards / keys — share the
         * generic classes that exist in vis_items.
         *
         * Q2PRO-X 2026-05-01 — new pickup strings from per-subtype
         * gitem entries: `Stimpack` (small), `Health` (medium —
         * legacy), `Health +25` (large), `Mega Health` (mega —
         * caught earlier).  Order: most-specific first. */
        if (Q_stristr(t, "Stimpack"))         { *out_class = VI_HEALTH_SMALL;  return true; }
        if (Q_stristr(t, "Health +25"))       { *out_class = VI_HEALTH_LARGE;  return true; }
        if (Q_stristr(t, "Health +10"))       { *out_class = VI_HEALTH_MEDIUM; return true; }
        if (Q_stristr(t, "Health"))           { *out_class = VI_HEALTH_MEDIUM; return true; }
        if (Q_stristr(t, "Armor Shard") ||
            Q_stristr(t, "Shard"))            { *out_class = VI_ARMOR_SHARD;   return true; }
        if (Q_stristr(t, "Bullets") ||
            Q_stristr(t, "Shells")  ||
            Q_stristr(t, "Cells")   ||
            Q_stristr(t, "Slugs")   ||
            Q_stristr(t, "Rockets") ||
            Q_stristr(t, "Grenades")) { *out_class = VI_AMMO; return true; }
    }

    return false;
}

static void da_mvd_pickup_cb(void *ud, const mvd_analytics_pickup_event_t *pe)
{
    (void)ud;
    if (s.pickups_count >= DA_MAX_PICKUPS) {
        s.pickups_truncated = true;
        return;
    }
    da_pickup_t *d = &s.pickups[s.pickups_count++];
    d->t    = pe->servertime_ms;
    d->slot = pe->slot;
    VectorCopy(pe->origin, d->origin);
    Q_strlcpy(d->player, pe->player, sizeof(d->player));
    Q_strlcpy(d->item,   pe->item,   sizeof(d->item));

    /* Classify for adaptive colouring — independent of whether
     * adaptive mode is currently on. Saves us reclassifying every
     * frame at draw time. */
    vis_item_class_t cls = VI_NONE;
    if (da_classify_pickup(pe, &cls)) {
        d->has_vis_class = true;
        d->vis_class     = cls;
    } else {
        d->has_vis_class = false;
        d->vis_class     = VI_NONE;
    }

    /* Q2PRO-X pickup synthesis: feed the timer cache so it can
     * synthesize virtual items for spawn points whose entities
     * never reached the .mvd2 stream because of the recorder's
     * PVS coverage. The DIT side classifies subtype from item
     * text and clusters by (subtype, origin within radius).
     *
     * Only forward INITIAL pickups (STAT_PICKUP_STRING just
     * transitioned). Refire events keep firing every 1s while the
     * pickup-message lingers in the player's HUD; their `origin`
     * is the player's CURRENT position (which has drifted away
     * from the actual spawn point), so they would balloon the
     * cluster anchor and create phantom spawn points across the
     * map. */
    if (pe->is_initial)
        DIT_OnPickupSynth(pe->item, pe->origin, pe->servertime_ms);
}

static void da_item_state_adapter(void *ud, const mvd_analytics_item_state_t *ev)
{
    DIT_OnItemState(ud, ev);
}

/* Scan summary callback — prints the list of distinct model paths
 * the scratch parser saw render but the server-side classifier did
 * not recognise as a tracked item kind. Gated on
 * `cl_demo_analytics_debug >= 2` to keep normal scans quiet. Useful
 * for diagnosing missing items: a recognised classification gap
 * surfaces as an entry here, whereas a true data-path gap shows up
 * as the item being absent from this list AND from the timer cache. */
static void da_mvd_scan_summary_cb(void *ud,
                                   const mvd_analytics_scan_summary_t *s)
{
    (void)ud;
    if (!s || s->count <= 0) return;
    if (!cl_demo_analytics_debug || cl_demo_analytics_debug->integer < 2)
        return;
    Com_Printf("demo_analytics: scan saw %d model path(s) the classifier "
               "returned NONE for:\n", s->count);
    for (int i = 0; i < s->count; i++)
        Com_Printf("  [%2d] %s\n", i, s->paths[i] ? s->paths[i] : "(null)");
}

static void da_run_mvd_scan(const char *path)
{
    DIT_OnScanStart();

    mvd_analytics_callbacks_t cb = {
        .player_sample = da_mvd_player_sample_cb,
        .frag_event    = da_mvd_frag_cb,
        .pickup_event  = da_mvd_pickup_cb,
        .item_state    = da_item_state_adapter,
        .scan_summary  = da_mvd_scan_summary_cb,
    };
    int sample_ms = cl_demo_analytics_sample_ms
                  ? cl_demo_analytics_sample_ms->integer : 250;
    int n = MVD_PreScanAnalytics(path, sample_ms, &cb, NULL);
    if (n >= 0) {
        s.source = DA_SRC_MVD_FULL;
        if (cl_demo_analytics_debug && cl_demo_analytics_debug->integer >= 1) {
            Com_Printf("demo_analytics: scanned \"%s\" — "
                       "%d samples, %d frags, %d pickups%s%s%s\n",
                       path,
                       s.samples_count, s.frags_count, s.pickups_count,
                       s.samples_truncated ? " [samples truncated]" : "",
                       s.frags_truncated   ? " [frags truncated]"   : "",
                       s.pickups_truncated ? " [pickups truncated]" : "");
        }
    } else {
        s.source = DA_SRC_MVD_FAIL;
        if (cl_demo_analytics_debug && cl_demo_analytics_debug->integer >= 1)
            Com_Printf("demo_analytics: failed to scan \"%s\"\n", path);
    }
    s.cells_dirty = true;
}

/* ---- DM2 live POV sampling ------------------------------------------ */

static void da_dm2_collect_live(void)
{
    if (cl_demo_analytics_dm2_mode &&
        cl_demo_analytics_dm2_mode->integer != 1)
        return;
    if (cls.state != ca_active)
        return;

    int sample_ms = cl_demo_analytics_sample_ms
                  ? cl_demo_analytics_sample_ms->integer : 250;
    /* Pause/seek-aware demo time.  Shared with item-timers so all
     * demo overlays run off the same clock. */
    int now = DIT_GetDisplayServertime();
    if (now - s.dm2_last_sample_ms < sample_ms)
        return;

    if (s.samples_count >= DA_MAX_SAMPLES) {
        s.samples_truncated = true;
        return;
    }

    da_sample_t *d = &s.samples[s.samples_count++];
    d->t    = now;
    d->slot = cl.clientNum;
    VectorScale(cl.frame.ps.pmove.origin, 0.125f, d->origin);
    s.dm2_last_sample_ms = now;
    s.cells_dirty = true;
}

/* ---- time scope filter --------------------------------------------- */

static void da_time_range(int *out_min, int *out_max)
{
    int ts = cl_demo_analytics_time_scope
           ? cl_demo_analytics_time_scope->integer : DA_TIMESCOPE_FULL;
    /* Use pause/seek-aware demo time — elapsed/window scopes
     * would otherwise jump around during scrubs and keep
     * "advancing" during pause. */
    int now = DIT_GetDisplayServertime();
    if (ts == DA_TIMESCOPE_ELAPSED) {
        *out_min = INT_MIN / 2;
        *out_max = now;
    } else if (ts == DA_TIMESCOPE_WINDOW) {
        int w = cl_demo_analytics_window_sec
              ? cl_demo_analytics_window_sec->integer : 60;
        if (w < 5)   w = 5;
        if (w > 600) w = 600;
        *out_min = now - w * 1000;
        *out_max = now;
    } else {
        *out_min = INT_MIN / 2;
        *out_max = INT_MAX / 2;
    }
}

/* ---- heat cell rebuild --------------------------------------------- */

static da_cell_t *da_find_cell(int ix, int iy)
{
    for (int i = 0; i < s.cells_count; i++) {
        if (s.cells[i].ix == ix && s.cells[i].iy == iy)
            return &s.cells[i];
    }
    return NULL;
}

static void da_rebuild_cells(void)
{
    s.cells_count = 0;
    VectorSet(s.world_min,  FLT_MAX,  FLT_MAX,  FLT_MAX);
    VectorSet(s.world_max, -FLT_MAX, -FLT_MAX, -FLT_MAX);

    float cell_sz = cl_demo_analytics_cell_size
                  ? cl_demo_analytics_cell_size->value : 128.0f;
    if (cell_sz < 32.0f)  cell_sz = 32.0f;
    if (cell_sz > 512.0f) cell_sz = 512.0f;

    int tmin, tmax;
    da_time_range(&tmin, &tmax);

    /* Pass 1 — world bounds across the full superset of filtered
     * data (samples + frags + pickups). Using the union means the
     * overview panel doesn't shift around as the user toggles
     * sublayers. */
    for (int i = 0; i < s.samples_count; i++) {
        da_sample_t *p = &s.samples[i];
        if (p->t < tmin || p->t > tmax) continue;
        if (p->origin[0] < s.world_min[0]) s.world_min[0] = p->origin[0];
        if (p->origin[1] < s.world_min[1]) s.world_min[1] = p->origin[1];
        if (p->origin[0] > s.world_max[0]) s.world_max[0] = p->origin[0];
        if (p->origin[1] > s.world_max[1]) s.world_max[1] = p->origin[1];
    }
    for (int i = 0; i < s.frags_count; i++) {
        da_frag_t *e = &s.frags[i];
        if (e->t < tmin || e->t > tmax) continue;
        if (e->v_origin[0] < s.world_min[0]) s.world_min[0] = e->v_origin[0];
        if (e->v_origin[1] < s.world_min[1]) s.world_min[1] = e->v_origin[1];
        if (e->v_origin[0] > s.world_max[0]) s.world_max[0] = e->v_origin[0];
        if (e->v_origin[1] > s.world_max[1]) s.world_max[1] = e->v_origin[1];
    }
    for (int i = 0; i < s.pickups_count; i++) {
        da_pickup_t *e = &s.pickups[i];
        if (e->t < tmin || e->t > tmax) continue;
        if (e->origin[0] < s.world_min[0]) s.world_min[0] = e->origin[0];
        if (e->origin[1] < s.world_min[1]) s.world_min[1] = e->origin[1];
        if (e->origin[0] > s.world_max[0]) s.world_max[0] = e->origin[0];
        if (e->origin[1] > s.world_max[1]) s.world_max[1] = e->origin[1];
    }

    /* Pass 2 — traffic binning. */
    for (int i = 0; i < s.samples_count; i++) {
        da_sample_t *p = &s.samples[i];
        if (p->t < tmin || p->t > tmax) continue;
        int ix = (int)floorf(p->origin[0] / cell_sz);
        int iy = (int)floorf(p->origin[1] / cell_sz);
        da_cell_t *c = da_find_cell(ix, iy);
        if (!c) {
            if (s.cells_count >= DA_MAX_CELLS) break;
            c = &s.cells[s.cells_count++];
            c->ix = ix; c->iy = iy;
            c->weight = 0;
            VectorClear(c->avg_origin);
        }
        c->weight += 1.0f;
        VectorAdd(c->avg_origin, p->origin, c->avg_origin);
    }
    for (int i = 0; i < s.cells_count; i++) {
        if (s.cells[i].weight > 0)
            VectorScale(s.cells[i].avg_origin,
                        1.0f / s.cells[i].weight,
                        s.cells[i].avg_origin);
    }

    s.cells_dirty = false;
    s.rebuild_mode            = da_mode_clamped();
    s.rebuild_cell_size       = (int)cell_sz;
    s.rebuild_time_scope      = cl_demo_analytics_time_scope
                              ? cl_demo_analytics_time_scope->integer : 0;
    s.rebuild_window_sec      = cl_demo_analytics_window_sec
                              ? cl_demo_analytics_window_sec->integer : 60;
    s.rebuild_window_center_ms = DIT_GetDisplayServertime();
}

static bool da_should_rebuild(void)
{
    if (s.cells_dirty) return true;
    if (s.rebuild_mode       != da_mode_clamped()) return true;
    if (cl_demo_analytics_cell_size &&
        s.rebuild_cell_size  != cl_demo_analytics_cell_size->integer) return true;
    if (cl_demo_analytics_time_scope &&
        s.rebuild_time_scope != cl_demo_analytics_time_scope->integer) return true;
    if (cl_demo_analytics_window_sec &&
        s.rebuild_window_sec != cl_demo_analytics_window_sec->integer) return true;
    /* For elapsed / window time-scope, bin contents drift with time
     * even without cvar changes. Rebuild every ~500 ms. */
    int ts = cl_demo_analytics_time_scope
           ? cl_demo_analytics_time_scope->integer : 0;
    if (ts != DA_TIMESCOPE_FULL) {
        if (abs(DIT_GetDisplayServertime() - s.rebuild_window_center_ms) >= 500)
            return true;
    }
    return false;
}

/* ---- public API ---------------------------------------------------- */

int DA_Mode(void)                 { return da_mode_clamped(); }
const char *DA_ModeLabel(void)    { return da_mode_label_for(da_mode_clamped()); }

const char *DA_StatusLabel(void)
{
    static char buf[96];
    if (s.source == DA_SRC_NONE) {
        Q_strlcpy(buf, "no demo", sizeof(buf));
        return buf;
    }
    Q_snprintf(buf, sizeof(buf), "%s: s%d f%d p%d",
               da_source_label(),
               s.samples_count, s.frags_count, s.pickups_count);
    return buf;
}

void DA_SetMode(int mode)
{
    if (!cl_demo_analytics_mode) return;
    if (mode < DA_MODE_FIRST) mode = DA_MODE_OFF;
    if (mode > DA_MODE_LAST)  mode = DA_MODE_ALL;
    Cvar_SetInteger(cl_demo_analytics_mode, mode, FROM_CONSOLE);
}

void DA_CycleMode(void)
{
    int next = da_mode_clamped() + 1;
    if (next > DA_MODE_LAST) next = DA_MODE_OFF;
    DA_SetMode(next);
}

bool DA_IsPopupRelevant(void)
{
    return s.source != DA_SRC_NONE;
}

void DA_OnDemoFrame(bool is_mvd, const char *mvd_path)
{
    /* The MVD pre-scan feeds BOTH the analytics panel and the item-timer
     * layer.  Either feature wanting data is enough reason to scan. */
    bool analytics_on = (da_mode_clamped() != DA_MODE_OFF);
    cvar_t *it_world  = Cvar_FindVar("cl_demo_item_timers_world");
    bool item_timers_on = (it_world && it_world->integer > 0);
    if (!analytics_on && !item_timers_on)
        return;

    if (is_mvd) {
        if (!mvd_path || !mvd_path[0])
            return;

        /* Path-latch: only scan once per distinct MVD path. */
        if (strcmp(s.path, mvd_path) != 0) {
            da_reset_all();
            Q_strlcpy(s.path, mvd_path, sizeof(s.path));
            if (cl_demo_analytics_mvd_autoscan &&
                cl_demo_analytics_mvd_autoscan->integer) {
                /* `da_run_mvd_scan` calls DIT_OnScanStart() internally
                 * which wipes the timer cache before re-feeding it. */
                da_run_mvd_scan(mvd_path);
            } else {
                /* Autoscan off — no DIT_OnScanStart will fire. Wipe
                 * the timer cache anyway so a previous demo's data
                 * doesn't surface on the new one's map. */
                s.source = DA_SRC_MVD_FAIL;
                DIT_OnDemoEnd();
            }
        }
    } else {
        /* DM2 live POV path — no file path to latch on. Clear
         * state on first entry into DM2 mode, then stream samples.
         *
         * Also clear the item-timer cache: .dm2 has no MVD pre-scan
         * stream, so DIT_OnItemState never fires on this path. If we
         * came from an .mvd2 session (or directly from .mvd2 → .dm2
         * with no "no-demo" frame between them), the DIT cache could
         * still hold the previous demo's items, which would render as
         * ghost timers on the .dm2 demo's map. Clearing here gives
         * the .dm2 path a clean "no timer data" state — which then
         * makes `dp_draw_item_strip` and `DIT_AddWorldOverlays` early
         * exit cleanly instead of drawing stale-map data. */
        if (s.source != DA_SRC_DM2_LIVE) {
            da_reset_all();
            DIT_OnDemoEnd();   // wipes DIT s.* for the dm2 transition
            s.source = DA_SRC_DM2_LIVE;
        }
        da_dm2_collect_live();
    }
}

void DA_OnDemoEnd(void)
{
    da_reset_all();
    DIT_OnDemoEnd();
}

/* Central per-frame lifecycle tick — called from CL_Frame regardless
 * of `cl_demoplayer_overlay` state, so the analytics / item-timer
 * backend scan+cleanup is not coupled to the demo player overlay
 * being visible. */
void DA_TickDemoPlayback(void)
{
    /* Drive once per transition; idempotent during a given playback. */
    static bool was_demo = false;

    bool mvd_active = MVD_IsDemoPlaying();
    bool dm2_active = (cls.demo.playback != 0) && !mvd_active;
    bool now_demo   = mvd_active || dm2_active;

    if (now_demo) {
        if (mvd_active) {
            const char *path = MVD_GetCurrentDemoPath();
            DA_OnDemoFrame(true, path);
        } else {
            DA_OnDemoFrame(false, NULL);
        }
        was_demo = true;
    } else {
        /* Edge: demo ended.  Fire cleanup exactly once. */
        if (was_demo) {
            DA_OnDemoEnd();
            was_demo = false;
        }
    }
}

/* Patch 4 — in-world translucent particles.
 *
 * Style gate:     style == world or style == both
 * Mode gate:      mode != off AND source != none
 * Budget:         cl_demo_analytics_draw_max_cells (traffic),
 *                 cl_demo_analytics_draw_max_events (frag+pickup)
 * Height:         cells averaged sample Z (from pmove.origin * 0.125);
 *                 events use their own stored origin (frag victim for
 *                 frag, pickup position for pickup). No ray-to-floor
 *                 fit — in-world dots float at sampled height.
 * Colour:         Same SCR_ParseColor-driven cvars as HUD overview.
 * Scale / alpha:  cl_demo_analytics_world_scale, _world_alpha.
 */
static void da_emit_particle(const vec3_t org, uint32_t rgba, float scale)
{
    particle_t p = { 0 };
    VectorCopy(org, p.origin);
    p.color    = -1;   // use rgba field
    p.rgba.u32 = rgba;
    p.scale    = scale;
    p.alpha    = ((rgba >> 24) & 0xff) / 255.0f;
    V_AddParticle(&p);
}

/* Render-only trail origin adjustment. `height_mode == 1 (feet)`
 * lowers the point toward the traversed floor path by a fixed
 * per-sample offset (feet_z + hover_z). Storage `s.samples[]` is
 * not mutated — this is purely a draw-time transform so jumps,
 * falls, stair geometry keep their vertical shape. */
static void da_trail_render_origin(const vec3_t in, vec3_t out)
{
    VectorCopy(in, out);
    if (cl_demo_analytics_trail_height_mode &&
        cl_demo_analytics_trail_height_mode->integer == 1) {
        float feet  = cl_demo_analytics_trail_feet_z
                    ? cl_demo_analytics_trail_feet_z->value : -24.0f;
        float hover = cl_demo_analytics_trail_hover_z
                    ? cl_demo_analytics_trail_hover_z->value : 4.0f;
        out[2] += feet + hover;
    }
}

/* Two-pass emit: larger translucent outline first, then the foreground
 * particle at the caller's original scale / colour. `*drawn` is
 * incremented by the outline when enabled so the cap accounting stays
 * honest. Skips outline when disabled OR when the budget is almost
 * exhausted (outline cost should never starve the foreground layer). */
static void da_emit_particle_outlined(const vec3_t org, uint32_t rgba,
                                      float scale, int *drawn, int cap)
{
    bool want_outline = cl_demo_analytics_trail_outline
                     && cl_demo_analytics_trail_outline->integer;
    if (want_outline && *drawn + 2 <= cap) {
        color_t oc = { .u8 = { 0, 0, 0, 0xff } };
        if (cl_demo_analytics_trail_outline_color)
            SCR_ParseColor(cl_demo_analytics_trail_outline_color->string, &oc);
        float oalpha = cl_demo_analytics_trail_outline_alpha
                     ? cl_demo_analytics_trail_outline_alpha->value : 0.65f;
        /* Outline alpha follows foreground alpha so fading dots fade
         * together with their outline. Multiply, not replace. */
        int fg_a  = (rgba >> 24) & 0xff;
        int out_a = (int)(fg_a * Q_clipf(oalpha, 0.0f, 1.0f));
        if (out_a < 0)   out_a = 0;
        if (out_a > 255) out_a = 255;
        float oscale = cl_demo_analytics_trail_outline_scale
                     ? cl_demo_analytics_trail_outline_scale->value : 1.6f;
        if (oscale < 1.0f) oscale = 1.0f;
        uint32_t oc_rgba = MakeColor(oc.u8[0], oc.u8[1], oc.u8[2], (byte)out_a);
        da_emit_particle(org, oc_rgba, scale * oscale);
        (*drawn)++;
    }
    da_emit_particle(org, rgba, scale);
    (*drawn)++;
}

/* In "trail" mode (lifetime > 0) alpha fades linearly from `base_alpha`
 * at event time to 0 at event_time + lifetime. Events in the future
 * (event.t > now) are skipped so nothing appears ahead of the
 * playhead. Returns 0..255 or -1 to mean "skip this event". */
static int da_trail_alpha(int event_t, int now, int lifetime_ms,
                          float base_alpha)
{
    if (event_t > now)                         return -1;  // future
    int age = now - event_t;
    if (age >= lifetime_ms)                    return -1;  // expired
    float t  = 1.0f - (float)age / (float)lifetime_ms;
    float a  = base_alpha * t;
    return (int)Q_clipf(a * 255.0f, 0.0f, 255.0f);
}

void DA_AddWorldOverlays(void)
{
    /* Demo-playback only — never leak scan data into live games.
     * Analytics shows frag hotspots / pickup spots / player traffic,
     * which on the same map as a live server would be a mild cheat.
     * `Q2PROX_DemoVisualActive()` is the canonical predicate —
     * covers both cls.demo.playback (.dm2) and MVD_IsDemoPlaying()
     * (.mvd2), and matches the feature's save/load scope gate. */
    if (!Q2PROX_DemoVisualActive()) return;
    int mode = da_mode_clamped();
    if (mode == DA_MODE_OFF) return;
    if (s.source == DA_SRC_NONE) return;

    int style = da_style_clamped();
    if (style == DA_STYLE_OVERVIEW) return;   // HUD-only

    float world_scale = cl_demo_analytics_world_scale
                      ? cl_demo_analytics_world_scale->value : 1.0f;
    if (world_scale < 0.25f) world_scale = 0.25f;
    if (world_scale > 4.0f)  world_scale = 4.0f;

    float world_alpha = cl_demo_analytics_world_alpha
                      ? cl_demo_analytics_world_alpha->value : 0.35f;

    /* Trail mode: per-event lifetime + fade. Bypasses cell aggregation
     * entirely so every sampled position becomes its own dot that
     * appears at playback_time(sample.t) and fades out over the
     * configured lifetime. */
    float lifetime_sec = cl_demo_analytics_world_lifetime_sec
                       ? cl_demo_analytics_world_lifetime_sec->value : 0.0f;
    bool trail_mode = lifetime_sec > 0.0f;
    int  lifetime_ms = (int)(lifetime_sec * 1000.0f);
    /* Trail-mode particle age + appearance depends on demo time —
     * use pause/seek-aware clock so trail dots don't "dance" when
     * the user pauses or scrubs the demo. */
    int  now = DIT_GetDisplayServertime();

    /* Non-trail mode still honors the HUD-shared rebuild so toggled
     * time-scope / cell-size affect both views without a separate
     * rebuild path. Trail mode walks raw samples and doesn't need it. */
    if (!trail_mode && da_should_rebuild())
        da_rebuild_cells();

    byte base_alpha_b = (byte)Q_clipf(world_alpha * 255.0f, 0.0f, 255.0f);

    bool want_traffic = (mode == DA_MODE_TRAFFIC || mode == DA_MODE_ALL);
    bool want_frags   = (mode == DA_MODE_FRAGS   || mode == DA_MODE_ALL);
    bool want_pickups = (mode == DA_MODE_PICKUPS || mode == DA_MODE_ALL);

    int tmin_hud, tmax_hud;
    da_time_range(&tmin_hud, &tmax_hud);

    color_t low  = { .u8 = { 0x20, 0x60, 0xff, 0xff } };
    color_t high = { .u8 = { 0xff, 0x40, 0x30, 0xff } };
    if (cl_demo_analytics_traffic_low_color)
        SCR_ParseColor(cl_demo_analytics_traffic_low_color->string,  &low);
    if (cl_demo_analytics_traffic_high_color)
        SCR_ParseColor(cl_demo_analytics_traffic_high_color->string, &high);

    color_t pc = { .u8 = { 0x55, 0xff, 0x88, 0xff } };
    if (cl_demo_analytics_pickup_color)
        SCR_ParseColor(cl_demo_analytics_pickup_color->string, &pc);

    color_t fc = { .u8 = { 0xff, 0x30, 0x30, 0xff } };
    if (cl_demo_analytics_frag_color)
        SCR_ParseColor(cl_demo_analytics_frag_color->string, &fc);

    int max_cells  = cl_demo_analytics_draw_max_cells
                   ? cl_demo_analytics_draw_max_cells->integer : 1200;
    int max_events = cl_demo_analytics_draw_max_events
                   ? cl_demo_analytics_draw_max_events->integer : 2000;

    /* Q2PRO-X: adaptive flag latched once for both trail and
     * aggregate paths. Pickup-event loops use it to pull from the
     * item-class palette; the traffic-trail loop in trail mode uses
     * it to pull a per-slot player colour from the player-highlight
     * palette so each player's path is visually distinct (otherwise
     * the whole map carries one colour and you can't tell who left
     * which trail). */
    bool world_adaptive = cl_demo_analytics_world_adaptive_colors &&
                          cl_demo_analytics_world_adaptive_colors->integer != 0;

    if (trail_mode) {
        /* Traffic — per-sample dots with lifetime fade. Per-slot
         * stride filter thins the trail (every Nth sample) so dense
         * sampling can still render readably. Optional line mode
         * connects consecutive drawn samples of the same slot with
         * a chain of interpolated particles (no new rendering
         * primitive needed). */
        if (want_traffic && max_cells > 0) {
            int stride = cl_demo_analytics_trail_stride
                       ? cl_demo_analytics_trail_stride->integer : 1;
            if (stride < 1)  stride = 1;
            if (stride > 20) stride = 20;

            bool lines_on = cl_demo_analytics_trail_lines
                          ? cl_demo_analytics_trail_lines->integer != 0
                          : false;
            color_t line_c = { .u8 = { 0xff, 0xff, 0xff, 0xff } };
            if (cl_demo_analytics_trail_line_color)
                SCR_ParseColor(cl_demo_analytics_trail_line_color->string, &line_c);

            /* Per-slot state. Sized to MAX_CLIENTS (256) so big-server
             * MVD recordings don't silently drop traffic samples
             * for slot >= 64. Stack cost is small (two int[256]
             * arrays = 2 KB total). */
            int   last_idx[MAX_CLIENTS];
            int   stride_ctr[MAX_CLIENTS];
            for (int i = 0; i < MAX_CLIENTS; i++) {
                last_idx[i]   = -1;
                stride_ctr[i] = 0;
            }

            int drawn = 0;
            for (int i = 0; i < s.samples_count && drawn < max_cells; i++) {
                da_sample_t *p = &s.samples[i];
                int slot = p->slot;
                if (slot < 0 || slot >= MAX_CLIENTS) continue;

                int a = da_trail_alpha(p->t, now, lifetime_ms, world_alpha);
                if (a < 0) {
                    /* Future or expired — don't drop last_idx here
                     * unconditionally: "expired" doesn't mean "chain
                     * broken" since a stale last_idx will just
                     * fail its own alpha check below. But future
                     * (p->t > now) needs to NOT advance stride_ctr,
                     * so we skip cleanly. */
                    continue;
                }

                /* Per-slot stride: only draw every Nth live sample. */
                int k = stride_ctr[slot]++;
                if (stride > 1 && (k % stride) != 0) continue;

                /* Adaptive: per-slot player-highlight colour for both
                 * the dot and the connecting line so each player has a
                 * distinct trail.  Falls back to traffic high colour
                 * (and the user's trail line colour) when adaptive is
                 * off or the player slot has no committed colour. */
                color_t dot_color  = high;
                color_t line_color = line_c;
                if (world_adaptive) {
                    color_t pcc;
                    if (VI_GetPlayerSlotColor(slot, &pcc)) {
                        dot_color  = pcc;
                        line_color = pcc;
                    }
                }

                uint32_t col = MakeColor(dot_color.u8[0], dot_color.u8[1],
                                         dot_color.u8[2], (byte)a);
                vec3_t cur_org;
                da_trail_render_origin(p->origin, cur_org);
                da_emit_particle_outlined(cur_org, col, 8.0f * world_scale,
                                          &drawn, max_cells);

                if (lines_on && last_idx[slot] >= 0 && drawn < max_cells) {
                    da_sample_t *prev = &s.samples[last_idx[slot]];
                    int pa = da_trail_alpha(prev->t, now, lifetime_ms,
                                            world_alpha);
                    if (pa > 0) {
                        /* Interpolate a short chain between prev->
                         * and current, with the same render-origin
                         * adjustment applied to BOTH endpoints so the
                         * line rides the same path as the dots. */
                        vec3_t prev_org;
                        da_trail_render_origin(prev->origin, prev_org);
                        vec3_t d; VectorSubtract(cur_org, prev_org, d);
                        float dist = VectorLength(d);
                        int   segs = (int)(dist / 24.0f);
                        if (segs < 2) segs = 2;
                        if (segs > 8) segs = 8;
                        for (int j = 1; j < segs && drawn < max_cells; j++) {
                            float t = (float)j / (float)segs;
                            int   la = (int)(pa + (a - pa) * t);
                            vec3_t m;
                            VectorMA(prev_org, t, d, m);
                            uint32_t lc = MakeColor(line_color.u8[0],
                                                    line_color.u8[1],
                                                    line_color.u8[2],
                                                    (byte)la);
                            da_emit_particle_outlined(m, lc,
                                                      4.0f * world_scale,
                                                      &drawn, max_cells);
                        }
                    }
                }

                last_idx[slot] = i;
            }
        }

        int event_budget = max_events;
        if (want_pickups && event_budget > 0) {
            for (int i = 0; i < s.pickups_count && event_budget > 0; i++) {
                da_pickup_t *e = &s.pickups[i];
                int a = da_trail_alpha(e->t, now, lifetime_ms, world_alpha);
                if (a < 0) continue;
                /* Adaptive override: known item class → highlight palette.
                 * Otherwise the configured pickup color (`pc`). */
                color_t use = pc;
                if (world_adaptive && e->has_vis_class) {
                    color_t hc;
                    if (VI_GetItemClassColor(e->vis_class, &hc))
                        use = hc;
                }
                uint32_t col = MakeColor(use.u8[0], use.u8[1], use.u8[2], (byte)a);
                da_emit_particle(e->origin, col, 6.0f * world_scale);
                event_budget--;
            }
        }
        if (want_frags && event_budget > 0) {
            for (int i = 0; i < s.frags_count && event_budget > 0; i++) {
                da_frag_t *e = &s.frags[i];
                int a = da_trail_alpha(e->t, now, lifetime_ms, world_alpha);
                if (a < 0) continue;
                uint32_t col = MakeColor(fc.u8[0], fc.u8[1], fc.u8[2], (byte)a);
                da_emit_particle(e->v_origin, col, 10.0f * world_scale);
                event_budget--;
            }
        }
        return;
    }

    /* Aggregate mode (lifetime == 0) — original behaviour: binned
     * traffic cells + flat-alpha event dots across the full
     * time_scope window. */
    if (want_traffic && s.cells_count > 0) {
        float max_w = 0;
        for (int i = 0; i < s.cells_count; i++)
            if (s.cells[i].weight > max_w) max_w = s.cells[i].weight;
        if (max_w < 1.0f) max_w = 1.0f;

        int drawn = 0;
        for (int i = 0; i < s.cells_count && drawn < max_cells; i++) {
            da_cell_t *c = &s.cells[i];
            float t = c->weight / max_w;
            byte r = (byte)(low.u8[0] * (1 - t) + high.u8[0] * t);
            byte g = (byte)(low.u8[1] * (1 - t) + high.u8[1] * t);
            byte b = (byte)(low.u8[2] * (1 - t) + high.u8[2] * t);
            uint32_t col = MakeColor(r, g, b, base_alpha_b);
            da_emit_particle(c->avg_origin, col, 8.0f * world_scale);
            drawn++;
        }
    }

    int event_budget = max_events;
    if (want_pickups && event_budget > 0) {
        uint32_t fallback_col = MakeColor(pc.u8[0], pc.u8[1], pc.u8[2], base_alpha_b);
        for (int i = 0; i < s.pickups_count && event_budget > 0; i++) {
            da_pickup_t *e = &s.pickups[i];
            if (e->t < tmin_hud || e->t > tmax_hud) continue;
            uint32_t col = fallback_col;
            if (world_adaptive && e->has_vis_class) {
                color_t hc;
                if (VI_GetItemClassColor(e->vis_class, &hc))
                    col = MakeColor(hc.u8[0], hc.u8[1], hc.u8[2], base_alpha_b);
            }
            da_emit_particle(e->origin, col, 6.0f * world_scale);
            event_budget--;
        }
    }
    if (want_frags && event_budget > 0) {
        uint32_t col = MakeColor(fc.u8[0], fc.u8[1], fc.u8[2], base_alpha_b);
        for (int i = 0; i < s.frags_count && event_budget > 0; i++) {
            da_frag_t *e = &s.frags[i];
            if (e->t < tmin_hud || e->t > tmax_hud) continue;
            da_emit_particle(e->v_origin, col, 10.0f * world_scale);
            event_budget--;
        }
    }
}

/* ---- overview panel rendering -------------------------------------- */

static void da_draw_panel_bg(int x, int y, int w, int h, float alpha)
{
    byte a = (byte)Q_clipf(alpha * 255.0f, 0.0f, 255.0f);
    R_DrawFill32(x, y, w, h, MakeColor(0, 0, 0, a));
    uint32_t border = MakeColor(180, 180, 180, 200);
    R_DrawFill32(x,           y,           w, 1, border);
    R_DrawFill32(x,           y + h - 1,   w, 1, border);
    R_DrawFill32(x,           y,           1, h, border);
    R_DrawFill32(x + w - 1,   y,           1, h, border);
}

static uint32_t da_lerp_color(const color_t *lo, const color_t *hi, float t)
{
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    byte r = (byte)(lo->u8[0] * (1 - t) + hi->u8[0] * t);
    byte g = (byte)(lo->u8[1] * (1 - t) + hi->u8[1] * t);
    byte b = (byte)(lo->u8[2] * (1 - t) + hi->u8[2] * t);
    byte a = (byte)(140 + 115 * t);
    return MakeColor(r, g, b, a);
}

void DA_DrawOverview(int hud_w, int hud_h, int font_pic)
{
    /* Demo-playback only — never leak scan data into live games.
     * Canonical predicate covers both .dm2 and .mvd2. */
    if (!Q2PROX_DemoVisualActive()) return;

    int mode = da_mode_clamped();
    if (mode == DA_MODE_OFF) return;

    int style = da_style_clamped();
    if (style == DA_STYLE_WORLD) return;   // world-only: skip HUD panel

    /* Gate on actually having a demo context; info command stays
     * available even when panel is hidden. */
    if (s.source == DA_SRC_NONE) return;

    if (da_should_rebuild())
        da_rebuild_cells();

    /* Panel: upper-right, conservative fixed size. */
    const int panel_w = 240;
    const int panel_h = 180;
    int px = hud_w - panel_w - 16;
    int py = 16;
    if (px < 8) px = 8;

    float panel_alpha = cl_demo_analytics_overview_alpha
                      ? cl_demo_analytics_overview_alpha->value : 0.75f;
    da_draw_panel_bg(px, py, panel_w, panel_h, panel_alpha);
    if (panel_alpha>0) AH_PickBox(AH_ANALYTICS,(vrect_t){px,py,panel_w,panel_h},hud_w,hud_h);

    /* Header line: mode + source + counts.  Trusted local labels.
     * Q2PRO-X 2026-04-26 Phase 3 (partial): route through Iskra when
     * cl_hud_font_mode=1.  da_mode_label_for/da_source_label return
     * compile-time strings, never server data. */
    char hdr[96];
    Q_snprintf(hdr, sizeof(hdr), "ana: %s  %s",
               da_mode_label_for(mode), da_source_label());
    if (IFaceFont_HudEnabled())
        IFaceFont_DrawHudString(px + 4, py + 2, 0, strlen(hdr), hdr, font_pic);
    else
        R_DrawString(px + 4, py + 2, 0, MAX_STRING_CHARS, hdr, font_pic);

    /* Map drawing area. */
    const int map_top    = py + 12;
    const int map_bottom = py + panel_h - 12;
    const int map_left   = px + 4;
    const int map_right  = px + panel_w - 4;
    const int map_w = map_right - map_left;
    const int map_h = map_bottom - map_top;

    float wx = s.world_max[0] - s.world_min[0];
    float wy = s.world_max[1] - s.world_min[1];
    if (wx < 1.0f || wy < 1.0f) {
        const char *empty = s.source == DA_SRC_DM2_LIVE
                              ? "dm2: collecting..."
                              : (s.source == DA_SRC_MVD_FAIL
                                    ? "mvd scan unavailable"
                                    : "no data yet");
        if (IFaceFont_HudEnabled()) {
            IFaceFont_DrawHudString(map_left, map_top + map_h / 2 - 4, 0,
                                 strlen(empty), empty, font_pic);
        } else {
            R_DrawString(map_left, map_top + map_h / 2 - 4, 0,
                         MAX_STRING_CHARS, empty, font_pic);
        }
        return;
    }
    float scale = map_w / wx;
    if (map_h / wy < scale) scale = map_h / wy;
    float ox = map_left + (map_w - wx * scale) * 0.5f;
    float oy = map_top  + (map_h - wy * scale) * 0.5f;

    int tmin, tmax;
    da_time_range(&tmin, &tmax);

    bool want_traffic = (mode == DA_MODE_TRAFFIC || mode == DA_MODE_ALL);
    bool want_frags   = (mode == DA_MODE_FRAGS   || mode == DA_MODE_ALL);
    bool want_pickups = (mode == DA_MODE_PICKUPS || mode == DA_MODE_ALL);

    /* --- Traffic cells --- */
    if (want_traffic && s.cells_count > 0) {
        float max_w = 0;
        for (int i = 0; i < s.cells_count; i++)
            if (s.cells[i].weight > max_w) max_w = s.cells[i].weight;
        if (max_w < 1.0f) max_w = 1.0f;

        color_t low  = { .u8 = { 0x20, 0x60, 0xff, 0xff } };
        color_t high = { .u8 = { 0xff, 0x40, 0x30, 0xff } };
        if (cl_demo_analytics_traffic_low_color)
            SCR_ParseColor(cl_demo_analytics_traffic_low_color->string,  &low);
        if (cl_demo_analytics_traffic_high_color)
            SCR_ParseColor(cl_demo_analytics_traffic_high_color->string, &high);

        float cell_sz = cl_demo_analytics_cell_size
                      ? cl_demo_analytics_cell_size->value : 128.0f;
        int   cell_px = (int)(scale * cell_sz);
        if (cell_px < 2) cell_px = 2;

        int max_cells = cl_demo_analytics_draw_max_cells
                      ? cl_demo_analytics_draw_max_cells->integer : 1200;
        int drawn = 0;
        for (int i = 0; i < s.cells_count && drawn < max_cells; i++) {
            da_cell_t *c = &s.cells[i];
            float t = c->weight / max_w;
            uint32_t col = da_lerp_color(&low, &high, t);
            int x = (int)(ox + (c->avg_origin[0] - s.world_min[0]) * scale);
            /* Invert Y so north on map matches north in world. */
            int y = (int)(oy + (s.world_max[1] - c->avg_origin[1]) * scale);
            R_DrawFill32(x - cell_px / 2, y - cell_px / 2,
                         cell_px, cell_px, col);
            drawn++;
        }
    }

    int max_events = cl_demo_analytics_draw_max_events
                   ? cl_demo_analytics_draw_max_events->integer : 2000;

    /* HUD event dots get an optional 1-px black border behind them
     * for readability against bright-colored traffic cells. Controlled
     * by the shared trail_outline toggle — one knob, both surfaces. */
    bool hud_outline = cl_demo_analytics_trail_outline
                    && cl_demo_analytics_trail_outline->integer;
    color_t hud_oc = { .u8 = { 0, 0, 0, 0xff } };
    if (cl_demo_analytics_trail_outline_color)
        SCR_ParseColor(cl_demo_analytics_trail_outline_color->string, &hud_oc);
    uint32_t hud_oc_rgba = MakeColor(hud_oc.u8[0], hud_oc.u8[1],
                                     hud_oc.u8[2], 200);

    /* --- Pickups (green dots) --- */
    if (want_pickups) {
        color_t pc = { .u8 = { 0x55, 0xff, 0x88, 0xff } };
        if (cl_demo_analytics_pickup_color)
            SCR_ParseColor(cl_demo_analytics_pickup_color->string, &pc);
        uint32_t fallback_col = MakeColor(pc.u8[0], pc.u8[1], pc.u8[2], 230);
        /* Q2PRO-X: HUD pickup dots also honour the world-adaptive
         * toggle so the toggle has uniform meaning across both
         * analytics surfaces ("recognized item pickup dots use the
         * highlight palette"). Unrecognized pickups still use the
         * manual pickup colour. Traffic cells / frag dots / legend
         * are unaffected — they have no per-event item identity. */
        bool world_adaptive = cl_demo_analytics_world_adaptive_colors &&
                              cl_demo_analytics_world_adaptive_colors->integer != 0;
        int drawn = 0;
        for (int i = 0; i < s.pickups_count && drawn < max_events; i++) {
            da_pickup_t *e = &s.pickups[i];
            if (e->t < tmin || e->t > tmax) continue;
            int x = (int)(ox + (e->origin[0] - s.world_min[0]) * scale);
            int y = (int)(oy + (s.world_max[1] - e->origin[1]) * scale);
            uint32_t col = fallback_col;
            if (world_adaptive && e->has_vis_class) {
                color_t hc;
                if (VI_GetItemClassColor(e->vis_class, &hc))
                    col = MakeColor(hc.u8[0], hc.u8[1], hc.u8[2], 230);
            }
            if (hud_outline)
                R_DrawFill32(x - 3, y - 3, 6, 6, hud_oc_rgba);
            R_DrawFill32(x - 2, y - 2, 4, 4, col);
            drawn++;
        }
    }

    /* --- Frags (red dots, drawn last = on top) --- */
    if (want_frags) {
        color_t fc = { .u8 = { 0xff, 0x30, 0x30, 0xff } };
        if (cl_demo_analytics_frag_color)
            SCR_ParseColor(cl_demo_analytics_frag_color->string, &fc);
        uint32_t col = MakeColor(fc.u8[0], fc.u8[1], fc.u8[2], 240);
        int drawn = 0;
        for (int i = 0; i < s.frags_count && drawn < max_events; i++) {
            da_frag_t *e = &s.frags[i];
            if (e->t < tmin || e->t > tmax) continue;
            int x = (int)(ox + (e->v_origin[0] - s.world_min[0]) * scale);
            int y = (int)(oy + (s.world_max[1] - e->v_origin[1]) * scale);
            if (hud_outline)
                R_DrawFill32(x - 4, y - 4, 8, 8, hud_oc_rgba);
            R_DrawFill32(x - 3, y - 3, 6, 6, col);
            drawn++;
        }
    }

    /* --- Legend / counts footer --- */
    if (cl_demo_analytics_show_legend &&
        cl_demo_analytics_show_legend->integer) {
        char legend[96];
        Q_snprintf(legend, sizeof(legend), "c%d e%d%s%s%s",
                   s.cells_count,
                   s.frags_count + s.pickups_count,
                   s.samples_truncated ? " !S" : "",
                   s.frags_truncated   ? " !F" : "",
                   s.pickups_truncated ? " !P" : "");
        if (IFaceFont_HudEnabled()) {
            IFaceFont_DrawHudString(px + 4, py + panel_h - 10, 0,
                                 strlen(legend), legend, font_pic);
        } else {
            R_DrawString(px + 4, py + panel_h - 10, 0,
                         MAX_STRING_CHARS, legend, font_pic);
        }
    }
}

/* ---- console commands ---------------------------------------------- */

static void DA_Info_f(void)
{
    /* Don't expose scan data outside active demo playback — that
     * state may describe a map the user is about to play on live. */
    if (!Q2PROX_DemoVisualActive()) {
        Com_Printf("demo_analytics_info: no active demo playback.\n");
        return;
    }
    Com_Printf("--- Demo Analytics ---\n");
    Com_Printf("  path:       %s\n", s.path[0] ? s.path : "(none)");
    Com_Printf("  source:     %s\n", da_source_label());
    Com_Printf("  mode:       %d (%s)\n", da_mode_clamped(), DA_ModeLabel());
    Com_Printf("  style:      %d\n", da_style_clamped());
    Com_Printf("  time_scope: %d\n",
               cl_demo_analytics_time_scope
               ? cl_demo_analytics_time_scope->integer : 0);
    Com_Printf("  samples:    %d%s (cap %d)\n",
               s.samples_count, s.samples_truncated ? " [truncated]" : "",
               DA_MAX_SAMPLES);
    Com_Printf("  frags:      %d%s (cap %d)\n",
               s.frags_count,   s.frags_truncated   ? " [truncated]" : "",
               DA_MAX_FRAGS);
    Com_Printf("  pickups:    %d%s (cap %d)\n",
               s.pickups_count, s.pickups_truncated ? " [truncated]" : "",
               DA_MAX_PICKUPS);
    /* Adaptive-color classification breakdown — quickly tells you
     * whether the icon configstring resolved and how many pickups
     * ended up with a known visibility class. */
    if (s.pickups_count > 0) {
        int classified = 0, unclassified = 0;
        int per_class[VI_COUNT] = { 0 };
        for (int i = 0; i < s.pickups_count; i++) {
            if (s.pickups[i].has_vis_class) {
                classified++;
                int ci = (int)s.pickups[i].vis_class;
                if (ci > 0 && ci < VI_COUNT)
                    per_class[ci]++;
            } else {
                unclassified++;
            }
        }
        bool world_adaptive = cl_demo_analytics_world_adaptive_colors &&
                              cl_demo_analytics_world_adaptive_colors->integer != 0;
        Com_Printf("  pickup adaptive: %s\n", world_adaptive ? "ON" : "off");
        Com_Printf("  pickups classified  : %d  (use highlight palette in adaptive ON)\n",
                   classified);
        Com_Printf("  pickups unclassified: %d  (always fall back to pickup_color)\n",
                   unclassified);
        if (classified > 0) {
            /* Names cover every VI_* class that da_classify_pickup
             * can emit — armor / weapons / powerups / health stems
             * plus ammo and the lesser weapons added in the text
             * fallback. Anything missing here would print as `?`,
             * which would be confusing diagnostic output. */
            static const char *cls_name[VI_COUNT] = {
                [VI_HEALTH_SMALL]      = "health_small",
                [VI_HEALTH_MEDIUM]     = "health_medium",
                [VI_HEALTH_LARGE]      = "health_large",
                [VI_HEALTH_MEGA]       = "health_mega",
                [VI_ARMOR_SHARD]       = "armor_shard",
                [VI_ARMOR_JACKET]      = "armor_jacket",
                [VI_ARMOR_COMBAT]      = "armor_combat",
                [VI_ARMOR_BODY]        = "armor_body",
                [VI_ARMOR_SCREEN]      = "armor_screen",
                [VI_ARMOR_SHIELD]      = "armor_shield",
                [VI_WEAPON_SHOTGUN]    = "weapon_shotgun",
                [VI_WEAPON_SSHOTGUN]   = "weapon_sshotgun",
                [VI_WEAPON_MACHINEGUN] = "weapon_machinegun",
                [VI_WEAPON_CHAINGUN]   = "weapon_chaingun",
                [VI_WEAPON_GRENADE]    = "weapon_grenade",
                [VI_WEAPON_ROCKET]     = "weapon_rocket",
                [VI_WEAPON_HYPERBLASTER]= "weapon_hyperblaster",
                [VI_WEAPON_RAILGUN]    = "weapon_railgun",
                [VI_WEAPON_BFG]        = "weapon_bfg",
                [VI_AMMO]              = "ammo",
                [VI_POWERUP]           = "powerup",
                [VI_KEY]               = "key",
            };
            for (int c = 1; c < VI_COUNT; c++) {
                if (per_class[c] > 0)
                    Com_Printf("    %-14s : %d\n",
                               cls_name[c] ? cls_name[c] : "?", per_class[c]);
            }
        }
        /* Sample of unique unclassified icons so the user can tell
         * if the classifier needs an extension (e.g. a new mod's
         * pickup icon name). Bounded to keep console quiet. */
        if (unclassified > 0) {
            Com_Printf("  unclassified item samples (up to 5):\n");
            int shown = 0;
            for (int i = 0; i < s.pickups_count && shown < 5; i++) {
                if (s.pickups[i].has_vis_class) continue;
                Com_Printf("    item=\"%s\"\n", s.pickups[i].item);
                shown++;
            }
        }
    }
    Com_Printf("  cells:      %d (cap %d)\n", s.cells_count, DA_MAX_CELLS);
    if (s.samples_count > 0) {
        Com_Printf("  world x:    %.0f .. %.0f\n",
                   s.world_min[0], s.world_max[0]);
        Com_Printf("  world y:    %.0f .. %.0f\n",
                   s.world_min[1], s.world_max[1]);
    }
}

static void DA_Rescan_f(void)
{
    /* Only rescan while an MVD is actively playing.  Using a stale
     * cached path from a prior session would re-load scan data that
     * the demo-only invariant requires be gone after playback ends. */
    if (!Q2PROX_DemoVisualActive() || !MVD_IsDemoPlaying()) {
        Com_Printf("demo_analytics_rescan: no active MVD demo playback.\n");
        return;
    }
    const char *cur = MVD_GetCurrentDemoPath();
    if (!cur || !cur[0]) {
        Com_Printf("demo_analytics_rescan: current demo path unavailable.\n");
        return;
    }
    /* Use the currently-playing path, not the latched cache value —
     * prevents a rescan of a prior demo if the latch is out of sync. */
    Q_strlcpy(s.path, cur, sizeof(s.path));
    if (s.source != DA_SRC_MVD_FULL && s.source != DA_SRC_MVD_FAIL)
        s.source = DA_SRC_MVD_FAIL; /* force the da_run_mvd_scan path */
    char path[MAX_OSPATH];
    Q_strlcpy(path, s.path, sizeof(path));
    da_reset_all();
    Q_strlcpy(s.path, path, sizeof(s.path));
    da_run_mvd_scan(path);
    Com_Printf("demo_analytics: rescanned \"%s\".\n", path);
}

/* ---- init / shutdown ----------------------------------------------- */

/* LOCAL scope: analytics is demo-playback-only, so edits during demo
 * watching autosave to baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg
 * — the dedicated visual profile for demo viewing.  Never saved into
 * baseq2/q2pro-x/q2pro-x.cfg (global), never leaks into live play.
 * Previewing frag hotspots / item locations on the same map as a live
 * server would otherwise be a mild cheat. */
#define DA_CVAR_ARCH  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)
#define DA_CVAR_DBG   (CVAR_Q2PROXCFG_GLOBAL)

void DA_Init(void)
{
    memset(&s, 0, sizeof(s));
    s.samples = Z_TagMallocz(sizeof(da_sample_t) * DA_MAX_SAMPLES, TAG_GENERAL);
    s.frags   = Z_TagMallocz(sizeof(da_frag_t)   * DA_MAX_FRAGS,   TAG_GENERAL);
    s.pickups = Z_TagMallocz(sizeof(da_pickup_t) * DA_MAX_PICKUPS, TAG_GENERAL);
    s.cells   = Z_TagMallocz(sizeof(da_cell_t)   * DA_MAX_CELLS,   TAG_GENERAL);
    da_reset_all();

    cl_demo_analytics_mode            = Cvar_Get("cl_demo_analytics_mode",            "0",     DA_CVAR_ARCH);
    cl_demo_analytics_style           = Cvar_Get("cl_demo_analytics_style",           "0",     DA_CVAR_ARCH);
    cl_demo_analytics_time_scope      = Cvar_Get("cl_demo_analytics_time_scope",      "0",     DA_CVAR_ARCH);
    cl_demo_analytics_window_sec      = Cvar_Get("cl_demo_analytics_window_sec",      "60",    DA_CVAR_ARCH);
    cl_demo_analytics_mvd_autoscan    = Cvar_Get("cl_demo_analytics_mvd_autoscan",    "1",     DA_CVAR_ARCH);
    cl_demo_analytics_dm2_mode        = Cvar_Get("cl_demo_analytics_dm2_mode",        "1",     DA_CVAR_ARCH);
    cl_demo_analytics_sample_ms       = Cvar_Get("cl_demo_analytics_sample_ms",       "250",   DA_CVAR_ARCH);
    cl_demo_analytics_cell_size       = Cvar_Get("cl_demo_analytics_cell_size",       "128",   DA_CVAR_ARCH);
    cl_demo_analytics_draw_max_cells  = Cvar_Get("cl_demo_analytics_draw_max_cells",  "1200",  DA_CVAR_ARCH);
    cl_demo_analytics_draw_max_events = Cvar_Get("cl_demo_analytics_draw_max_events", "2000",  DA_CVAR_ARCH);
    cl_demo_analytics_overview_alpha  = Cvar_Get("cl_demo_analytics_overview_alpha",  "0.75",  DA_CVAR_ARCH);
    cl_demo_analytics_world_alpha     = Cvar_Get("cl_demo_analytics_world_alpha",     "0.35",  DA_CVAR_ARCH);
    cl_demo_analytics_world_scale     = Cvar_Get("cl_demo_analytics_world_scale",     "1.0",   DA_CVAR_ARCH);
    cl_demo_analytics_world_lifetime_sec = Cvar_Get("cl_demo_analytics_world_lifetime_sec", "0", DA_CVAR_ARCH);
    cl_demo_analytics_trail_stride       = Cvar_Get("cl_demo_analytics_trail_stride",       "1",       DA_CVAR_ARCH);
    cl_demo_analytics_trail_lines        = Cvar_Get("cl_demo_analytics_trail_lines",        "0",       DA_CVAR_ARCH);
    cl_demo_analytics_trail_line_color   = Cvar_Get("cl_demo_analytics_trail_line_color",   "#ffffff", DA_CVAR_ARCH);
    cl_demo_analytics_trail_height_mode  = Cvar_Get("cl_demo_analytics_trail_height_mode",  "1",       DA_CVAR_ARCH);
    cl_demo_analytics_trail_feet_z       = Cvar_Get("cl_demo_analytics_trail_feet_z",       "-24",     DA_CVAR_ARCH);
    cl_demo_analytics_trail_hover_z      = Cvar_Get("cl_demo_analytics_trail_hover_z",      "4",       DA_CVAR_ARCH);
    cl_demo_analytics_trail_outline      = Cvar_Get("cl_demo_analytics_trail_outline",      "1",       DA_CVAR_ARCH);
    cl_demo_analytics_trail_outline_color = Cvar_Get("cl_demo_analytics_trail_outline_color", "#000000", DA_CVAR_ARCH);
    cl_demo_analytics_trail_outline_alpha = Cvar_Get("cl_demo_analytics_trail_outline_alpha", "0.65",   DA_CVAR_ARCH);
    cl_demo_analytics_trail_outline_scale = Cvar_Get("cl_demo_analytics_trail_outline_scale", "1.6",    DA_CVAR_ARCH);
    cl_demo_analytics_show_legend     = Cvar_Get("cl_demo_analytics_show_legend",     "1",     DA_CVAR_ARCH);
    cl_demo_analytics_traffic_low_color  = Cvar_Get("cl_demo_analytics_traffic_low_color",  "#2060ff", DA_CVAR_ARCH);
    cl_demo_analytics_traffic_high_color = Cvar_Get("cl_demo_analytics_traffic_high_color", "#ff4030", DA_CVAR_ARCH);
    cl_demo_analytics_frag_color      = Cvar_Get("cl_demo_analytics_frag_color",      "#ff3030", DA_CVAR_ARCH);
    cl_demo_analytics_pickup_color    = Cvar_Get("cl_demo_analytics_pickup_color",    "#55ff88", DA_CVAR_ARCH);
    cl_demo_analytics_world_adaptive_colors = Cvar_Get("cl_demo_analytics_world_adaptive_colors", "0", DA_CVAR_ARCH);
    cl_demo_analytics_debug           = Cvar_Get("cl_demo_analytics_debug",           "0",     DA_CVAR_DBG);

    DIT_Init();
    Cmd_AddCommand("demo_analytics_info",    DA_Info_f);
    Cmd_AddCommand("demo_analytics_rescan",  DA_Rescan_f);
    Cmd_AddCommand("demo_item_timers_info",  DIT_PrintInfo);
}

void DA_Shutdown(void)
{
    Cmd_RemoveCommand("demo_analytics_info");
    Cmd_RemoveCommand("demo_analytics_rescan");
    Cmd_RemoveCommand("demo_item_timers_info");
    DIT_Shutdown();
    Z_Free(s.samples); s.samples = NULL;
    Z_Free(s.frags);   s.frags   = NULL;
    Z_Free(s.pickups); s.pickups = NULL;
    Z_Free(s.cells);   s.cells   = NULL;
}
