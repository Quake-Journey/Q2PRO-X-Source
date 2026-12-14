/*
===========================================================================
demo_item_timers.c — Q2PRO-X demo item respawn timer cache

Feeds off the MVD_PreScanAnalytics item_state event stream.
See demo_item_timers.h for the public API.
===========================================================================
*/

#include "client.h"
#include "arena_hud.h"
#include "demo_item_timers.h"
#include "live_item_timers.h"
#include "interface_font.h"
#include "refresh/refresh.h"
#include <math.h>

/* Pull in the server-side event type for the callback.  Included here
 * only, not from the public header, to keep the client/server boundary
 * clean for all other consumers of demo_item_timers.h. */
#include "server/server.h"

/* Adaptive timer colours pull from the highlight palette via the
 * vis_items public getter. Manual per-item cvars accept the same
 * raw `#RRGGBB` form as the analytics colour cvars. */
#include "vis_items.h"

/* ---- storage limits ---------------------------------------------------- */

#define DIT_MAX_ITEMS          64    /* distinct item entities per demo */
#define DIT_MAX_EVT_PER_ITEM  256    /* lifecycle events per item */

/* ---- internal types ------------------------------------------------------ */

typedef struct {
    int  servertime_ms;
    bool visible;   /* true = appeared/respawned; false = taken/removed */
} dit_ev_t;

/* Forward declaration — subtype enum defined below. */
struct dit_item_s;
typedef struct {
    bool valid;
    int  entity_num;
    dit_item_kind_t kind;
    int  subtype;                 /* dit_subtype_t classified from model path */
    char model[MAX_QPATH];
    vec3_t anchor;
    bool   anchor_set;

    dit_ev_t events[DIT_MAX_EVT_PER_ITEM];
    int      ev_count;
    bool     ev_truncated;

    /* Derived from the last observed complete hidden→visible cycle.
     * 0 = not enough data yet. */
    int respawn_interval_ms;
} dit_item_t;

/* LOCAL scope: item-timers are demo-playback-only, so edits during
 * demo watching autosave to baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg
 * — the dedicated visual profile for demo viewing.  Never saved into
 * baseq2/q2pro-x/q2pro-x.cfg (global), never leaks into live play. */
#define DIT_CVAR_ARCH  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

static cvar_t *cl_demo_item_timers_world;
static cvar_t *cl_demo_item_timers_world_alpha;
static cvar_t *cl_demo_item_timers_world_scale;

/* Per-subtype category toggles — which items the layer tracks/draws. */
static cvar_t *cl_demo_item_timers_show_armor_green;
static cvar_t *cl_demo_item_timers_show_armor_yellow;
static cvar_t *cl_demo_item_timers_show_armor_red;
static cvar_t *cl_demo_item_timers_show_quad;
static cvar_t *cl_demo_item_timers_show_invuln;
static cvar_t *cl_demo_item_timers_show_silencer;
static cvar_t *cl_demo_item_timers_show_breather;
static cvar_t *cl_demo_item_timers_show_enviro;
static cvar_t *cl_demo_item_timers_show_adrenal;
static cvar_t *cl_demo_item_timers_show_rl;
static cvar_t *cl_demo_item_timers_show_bfg;
static cvar_t *cl_demo_item_timers_show_rail;
static cvar_t *cl_demo_item_timers_show_megahealth;
static cvar_t *cl_demo_item_timers_show_power_screen;
static cvar_t *cl_demo_item_timers_show_power_shield;

/* Q2PRO-X adaptive colour mode toggle (off by default). */
static cvar_t *cl_demo_item_timers_adaptive_colors;

/* Per-item manual colour cvars — text + ring per subtype. Default
 * `inherit` means "fall through to the legacy hard-coded colour"
 * (i.e. existing visuals unchanged until the user picks a colour).
 * Adaptive mode wins over manual; manual wins over legacy. */
static cvar_t *cl_dit_armor_jacket_text_color;
static cvar_t *cl_dit_armor_jacket_ring_color;
static cvar_t *cl_dit_armor_combat_text_color;
static cvar_t *cl_dit_armor_combat_ring_color;
static cvar_t *cl_dit_armor_body_text_color;
static cvar_t *cl_dit_armor_body_ring_color;
static cvar_t *cl_dit_quad_text_color;
static cvar_t *cl_dit_quad_ring_color;
static cvar_t *cl_dit_invuln_text_color;
static cvar_t *cl_dit_invuln_ring_color;
static cvar_t *cl_dit_silencer_text_color;
static cvar_t *cl_dit_silencer_ring_color;
static cvar_t *cl_dit_breather_text_color;
static cvar_t *cl_dit_breather_ring_color;
static cvar_t *cl_dit_enviro_text_color;
static cvar_t *cl_dit_enviro_ring_color;
static cvar_t *cl_dit_adrenal_text_color;
static cvar_t *cl_dit_adrenal_ring_color;
static cvar_t *cl_dit_rl_text_color;
static cvar_t *cl_dit_rl_ring_color;
static cvar_t *cl_dit_bfg_text_color;
static cvar_t *cl_dit_bfg_ring_color;
static cvar_t *cl_dit_rail_text_color;
static cvar_t *cl_dit_rail_ring_color;
static cvar_t *cl_dit_megahealth_text_color;
static cvar_t *cl_dit_megahealth_ring_color;
static cvar_t *cl_dit_power_screen_text_color;
static cvar_t *cl_dit_power_screen_ring_color;
static cvar_t *cl_dit_power_shield_text_color;
static cvar_t *cl_dit_power_shield_ring_color;

/* Finer-grained subtype derived from the model path fragment.  Used
 * only for the per-item category toggle — the coarse kind enum still
 * drives colour theming. */
typedef enum {
    DIT_SUB_NONE = 0,
    DIT_SUB_ARMOR_GREEN,
    DIT_SUB_ARMOR_YELLOW,
    DIT_SUB_ARMOR_RED,
    DIT_SUB_QUAD,
    DIT_SUB_INVULN,
    DIT_SUB_SILENCER,
    DIT_SUB_BREATHER,
    DIT_SUB_ENVIRO,
    DIT_SUB_ADRENAL,
    DIT_SUB_RL,
    DIT_SUB_BFG,
    DIT_SUB_RAIL,
    DIT_SUB_MEGA_HEALTH,
    DIT_SUB_POWER_SCREEN,
    DIT_SUB_POWER_SHIELD,
} dit_subtype_t;

static dit_subtype_t dit_classify_subtype(const char *model)
{
    if (!model || !model[0]) return DIT_SUB_NONE;
    if (strstr(model, "armor/jacket")) return DIT_SUB_ARMOR_GREEN;
    if (strstr(model, "armor/combat")) return DIT_SUB_ARMOR_YELLOW;
    if (strstr(model, "armor/body"))   return DIT_SUB_ARMOR_RED;
    if (strstr(model, "quaddama"))     return DIT_SUB_QUAD;
    if (strstr(model, "invulner"))     return DIT_SUB_INVULN;
    if (strstr(model, "silencer"))     return DIT_SUB_SILENCER;
    if (strstr(model, "breather"))     return DIT_SUB_BREATHER;
    if (strstr(model, "enviro"))       return DIT_SUB_ENVIRO;
    if (strstr(model, "adrenal"))      return DIT_SUB_ADRENAL;
    if (strstr(model, "g_rocket"))     return DIT_SUB_RL;
    if (strstr(model, "g_bfg"))        return DIT_SUB_BFG;
    if (strstr(model, "g_rail"))       return DIT_SUB_RAIL;
    if (strstr(model, "mega_h"))       return DIT_SUB_MEGA_HEALTH;
    if (strstr(model, "armor/screen")) return DIT_SUB_POWER_SCREEN;
    if (strstr(model, "armor/shield")) return DIT_SUB_POWER_SHIELD;
    return DIT_SUB_NONE;
}

/* Q2PRO-X: classify a pickup STAT_PICKUP_STRING text into a
 * dit_subtype.  Used by the pickup-synthesis path to derive
 * virtual items for entities the MVD scan never saw.  Order:
 * most-specific patterns first (Mega before generic Health,
 * Power Shield before Body, etc.). */
static dit_subtype_t dit_classify_subtype_text(const char *text)
{
    if (!text || !text[0]) return DIT_SUB_NONE;
    /* Multi-word matches first */
    if (Q_stristr(text, "Mega Health"))      return DIT_SUB_MEGA_HEALTH;
    if (Q_stristr(text, "Power Screen"))     return DIT_SUB_POWER_SCREEN;
    if (Q_stristr(text, "Power Shield"))     return DIT_SUB_POWER_SHIELD;
    if (Q_stristr(text, "Jacket Armor"))     return DIT_SUB_ARMOR_GREEN;
    if (Q_stristr(text, "Combat Armor"))     return DIT_SUB_ARMOR_YELLOW;
    if (Q_stristr(text, "Body Armor"))       return DIT_SUB_ARMOR_RED;
    if (Q_stristr(text, "Environment Suit")) return DIT_SUB_ENVIRO;
    if (Q_stristr(text, "Rocket Launcher"))  return DIT_SUB_RL;
    /* Single-word matches */
    if (Q_stristr(text, "Quad"))             return DIT_SUB_QUAD;
    if (Q_stristr(text, "Invulnerability"))  return DIT_SUB_INVULN;
    if (Q_stristr(text, "Silencer"))         return DIT_SUB_SILENCER;
    if (Q_stristr(text, "Rebreather"))       return DIT_SUB_BREATHER;
    if (Q_stristr(text, "Adrenaline"))       return DIT_SUB_ADRENAL;
    if (Q_stristr(text, "Railgun"))          return DIT_SUB_RAIL;
    if (Q_stristr(text, "BFG"))              return DIT_SUB_BFG;
    return DIT_SUB_NONE;
}

/* Q2PRO-X: canonical model path for a subtype, used when synth
 * items need to render their 3D ghost (we don't have a real
 * configstring entry for synthesized items — derive from subtype). */
static const char *dit_subtype_model_path(dit_subtype_t st)
{
    switch (st) {
    case DIT_SUB_ARMOR_GREEN:  return "models/items/armor/jacket/tris.md2";
    case DIT_SUB_ARMOR_YELLOW: return "models/items/armor/combat/tris.md2";
    case DIT_SUB_ARMOR_RED:    return "models/items/armor/body/tris.md2";
    case DIT_SUB_QUAD:         return "models/items/quaddama/tris.md2";
    case DIT_SUB_INVULN:       return "models/items/invulner/tris.md2";
    case DIT_SUB_SILENCER:     return "models/items/silencer/tris.md2";
    case DIT_SUB_BREATHER:     return "models/items/breather/tris.md2";
    case DIT_SUB_ENVIRO:       return "models/items/enviro/tris.md2";
    case DIT_SUB_ADRENAL:      return "models/items/adrenal/tris.md2";
    case DIT_SUB_RL:           return "models/weapons/g_rocket/tris.md2";
    case DIT_SUB_BFG:          return "models/weapons/g_bfg/tris.md2";
    case DIT_SUB_RAIL:         return "models/weapons/g_rail/tris.md2";
    case DIT_SUB_MEGA_HEALTH:  return "models/items/mega_h/tris.md2";
    case DIT_SUB_POWER_SCREEN: return "models/items/armor/screen/tris.md2";
    case DIT_SUB_POWER_SHIELD: return "models/items/armor/shield/tris.md2";
    default:                   return "";
    }
}

/* Map subtype to coarse kind (for kind-color bar in strip etc.). */
static dit_item_kind_t dit_subtype_to_kind(dit_subtype_t st)
{
    switch (st) {
    case DIT_SUB_ARMOR_GREEN:
    case DIT_SUB_ARMOR_YELLOW:
    case DIT_SUB_ARMOR_RED:
    case DIT_SUB_POWER_SCREEN:
    case DIT_SUB_POWER_SHIELD:  return DIT_KIND_ARMOR;
    case DIT_SUB_MEGA_HEALTH:   return DIT_KIND_HEALTH;
    case DIT_SUB_QUAD:
    case DIT_SUB_INVULN:
    case DIT_SUB_SILENCER:
    case DIT_SUB_BREATHER:
    case DIT_SUB_ENVIRO:
    case DIT_SUB_ADRENAL:       return DIT_KIND_POWERUP;
    case DIT_SUB_RL:
    case DIT_SUB_BFG:
    case DIT_SUB_RAIL:          return DIT_KIND_WEAPON;
    default:                    return DIT_KIND_NONE;
    }
}

static bool dit_subtype_enabled(dit_subtype_t st)
{
    switch (st) {
    case DIT_SUB_ARMOR_GREEN:  return cl_demo_item_timers_show_armor_green  && cl_demo_item_timers_show_armor_green->integer;
    case DIT_SUB_ARMOR_YELLOW: return cl_demo_item_timers_show_armor_yellow && cl_demo_item_timers_show_armor_yellow->integer;
    case DIT_SUB_ARMOR_RED:    return cl_demo_item_timers_show_armor_red    && cl_demo_item_timers_show_armor_red->integer;
    case DIT_SUB_QUAD:         return cl_demo_item_timers_show_quad         && cl_demo_item_timers_show_quad->integer;
    case DIT_SUB_INVULN:       return cl_demo_item_timers_show_invuln       && cl_demo_item_timers_show_invuln->integer;
    case DIT_SUB_SILENCER:     return cl_demo_item_timers_show_silencer     && cl_demo_item_timers_show_silencer->integer;
    case DIT_SUB_BREATHER:     return cl_demo_item_timers_show_breather     && cl_demo_item_timers_show_breather->integer;
    case DIT_SUB_ENVIRO:       return cl_demo_item_timers_show_enviro       && cl_demo_item_timers_show_enviro->integer;
    case DIT_SUB_ADRENAL:      return cl_demo_item_timers_show_adrenal      && cl_demo_item_timers_show_adrenal->integer;
    case DIT_SUB_RL:           return cl_demo_item_timers_show_rl           && cl_demo_item_timers_show_rl->integer;
    case DIT_SUB_BFG:          return cl_demo_item_timers_show_bfg          && cl_demo_item_timers_show_bfg->integer;
    case DIT_SUB_RAIL:         return cl_demo_item_timers_show_rail         && cl_demo_item_timers_show_rail->integer;
    case DIT_SUB_MEGA_HEALTH:  return cl_demo_item_timers_show_megahealth   && cl_demo_item_timers_show_megahealth->integer;
    case DIT_SUB_POWER_SCREEN: return cl_demo_item_timers_show_power_screen && cl_demo_item_timers_show_power_screen->integer;
    case DIT_SUB_POWER_SHIELD: return cl_demo_item_timers_show_power_shield && cl_demo_item_timers_show_power_shield->integer;
    default: return false;
    }
}

/* ---- pickup-synthesis cluster engine ----------------------------------- */

#define DIT_MAX_SYNTH_CLUSTERS    32      /* per (subtype, location) */
/* Cluster radius — players touch an item from any approach angle
 * within ~64 trigger units; the cluster centroid converges to the
 * item position but early-bird pickups can land at the edge. 128
 * gives a comfortable margin without fusing distinct items on
 * most map layouts (typical inter-item spacing is 200+ units). */
#define DIT_SYNTH_CLUSTER_RADIUS  128.0f
#define DIT_SYNTH_PICKUP_TIMES    32      /* per cluster */

typedef struct {
    bool          valid;
    dit_subtype_t subtype;
    vec3_t        anchor;          /* running average */
    int           anchor_count;    /* n in average */
    int           pickup_times[DIT_SYNTH_PICKUP_TIMES];
    int           pickup_time_count;
    bool          pickup_times_truncated;
} dit_synth_cluster_t;

static struct {
    bool filled;   /* true once at least one scan has run */

    dit_item_t items[DIT_MAX_ITEMS];
    int        item_count;
    bool       items_truncated;

    /* Earliest first-visible timestamp across all tracked items.
     * Real map spawns all appear at frame 1 (demo t=0), or at a
     * small common offset if the demo was recorded after warmup.
     * Dropped weapons first become visible later — when a player
     * dies carrying one.  We use the delta between each item's
     * first-visible time and this earliest value to filter drops
     * out of the display. */
    int  earliest_first_vis_ms;
    bool earliest_first_vis_set;

    /* Q2PRO-X pickup synthesis: virtual items derived from
     * STAT_PICKUP_STRING events when the MVD entity stream never
     * delivered the real entity (recorder PVS coverage gap).
     * Clusters keyed by (subtype, origin within RADIUS).  Real
     * entities for the same subtype within RADIUS suppress synth
     * output at GetItemInfos time. */
    dit_synth_cluster_t synth[DIT_MAX_SYNTH_CLUSTERS];
    int                 synth_count;
    bool                synth_truncated;
} s;

/* Items whose first visible event is more than this many ms after
 * the earliest first-visible are treated as dropped weapons and
 * hidden from the display.  10 s is generous — real map items
 * appear within the first few frames. */
#define DIT_DROP_THRESHOLD_MS  10000

/* Minimum respawn interval considered "real spawn-point". Real Q2
 * map spawns have 20s+ intervals (jackets ~20s, mega ~60s, RL
 * ~30s). A measured interval below this floor — say 1s flicker —
 * almost certainly comes from in-flight projectiles whose model
 * configstring matches a weapon path (e.g. some `g_rocket`-named
 * dropped weapons sliding through pickup→drop cycles every few
 * frames), or ground-dropped weapons being passed between players
 * mid-fight. Filter them so the strip doesn't fill with junk
 * entries that confuse the user. */
#define DIT_MIN_REAL_INTERVAL_MS  5000

/* Upper bound for "this is a real spawn-point's respawn cycle".
 * Anything in [DIT_MIN_REAL_INTERVAL_MS, DIT_MAX_REAL_INTERVAL_MS]
 * counts as a sane, observed spawn cycle and EARNS late-fv tolerance.
 * Mega Health = 60 s, Power Shield/Screen up to ~90 s on some mods.
 * 120 s is comfortable headroom; truly dropped weapons that get
 * picked up many minutes apart will fall outside this band and
 * still be caught by the late-fv heuristic below. */
#define DIT_MAX_REAL_INTERVAL_MS  120000

static bool dit_is_drop(const dit_item_t *it)
{
    if (it->ev_count == 0)         return false;

    /* Sub-second / few-second cycle = not a real spawn-point.
     * Filter regardless of whether first-visible was at frame 0
     * or later — a dropped weapon at z below the floor with a
     * 600 ms cycle is just as bogus whether it appeared in the
     * baseline or 30 s in. */
    if (it->respawn_interval_ms > 0 &&
        it->respawn_interval_ms < DIT_MIN_REAL_INTERVAL_MS)
        return true;

    /* Stable, sane respawn interval observed → this is a real
     * spawn point. The late-fv heuristic below would otherwise
     * misfire on long-respawn items (Mega Health, Power Shield)
     * when the recorder joined right after a take and the first
     * respawn cycle lands well past `earliest+10s`. */
    if (it->respawn_interval_ms >= DIT_MIN_REAL_INTERVAL_MS &&
        it->respawn_interval_ms <= DIT_MAX_REAL_INTERVAL_MS)
        return false;

    if (!s.earliest_first_vis_set) return false;
    if (!it->events[0].visible)    return false;
    return it->events[0].servertime_ms
           > s.earliest_first_vis_ms + DIT_DROP_THRESHOLD_MS;
}

/* ---- helpers ------------------------------------------------------------- */

static int find_item_by_ent(int entity_num)
{
    for (int i = 0; i < s.item_count; i++) {
        if (s.items[i].entity_num == entity_num)
            return i;
    }
    return -1;
}

static int alloc_item(int entity_num, dit_item_kind_t kind, const char *model)
{
    if (s.item_count >= DIT_MAX_ITEMS) {
        s.items_truncated = true;
        return -1;
    }
    int idx = s.item_count++;
    dit_item_t *it = &s.items[idx];
    memset(it, 0, sizeof(*it));
    it->valid      = true;
    it->entity_num = entity_num;
    it->kind       = kind;
    Q_strlcpy(it->model, model ? model : "", sizeof(it->model));
    it->subtype    = (int)dit_classify_subtype(it->model);
    return idx;
}

/* Recompute respawn_interval_ms from the event list.  Scans backward from
 * the end to find the most recent complete (hidden, visible) pair and uses
 * visible_ms - hidden_ms as the interval. */
static void recompute_interval(dit_item_t *it)
{
    int last_hidden_ms = -1;
    for (int i = 0; i < it->ev_count; i++) {
        if (!it->events[i].visible) {
            last_hidden_ms = it->events[i].servertime_ms;
        } else if (last_hidden_ms >= 0) {
            /* Complete cycle observed. */
            int interval = it->events[i].servertime_ms - last_hidden_ms;
            if (interval > 0)
                it->respawn_interval_ms = interval;
            last_hidden_ms = -1; /* reset for next cycle */
        }
    }
}

/* ---- public API ---------------------------------------------------------- */

void DIT_Init(void)
{
    memset(&s, 0, sizeof(s));
    cl_demo_item_timers_world       = Cvar_Get("cl_demo_item_timers_world",       "0",    DIT_CVAR_ARCH);
    cl_demo_item_timers_world_alpha = Cvar_Get("cl_demo_item_timers_world_alpha", "0.4",  DIT_CVAR_ARCH);
    cl_demo_item_timers_world_scale = Cvar_Get("cl_demo_item_timers_world_scale", "1.0",  DIT_CVAR_ARCH);

    /* Per-subtype toggles — armor + powerups on by default, weapons off. */
    cl_demo_item_timers_show_armor_green  = Cvar_Get("cl_demo_item_timers_show_armor_green",  "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_armor_yellow = Cvar_Get("cl_demo_item_timers_show_armor_yellow", "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_armor_red    = Cvar_Get("cl_demo_item_timers_show_armor_red",    "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_quad         = Cvar_Get("cl_demo_item_timers_show_quad",         "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_invuln       = Cvar_Get("cl_demo_item_timers_show_invuln",       "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_silencer     = Cvar_Get("cl_demo_item_timers_show_silencer",     "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_breather     = Cvar_Get("cl_demo_item_timers_show_breather",     "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_enviro       = Cvar_Get("cl_demo_item_timers_show_enviro",       "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_adrenal      = Cvar_Get("cl_demo_item_timers_show_adrenal",      "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_rl           = Cvar_Get("cl_demo_item_timers_show_rl",           "0", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_bfg          = Cvar_Get("cl_demo_item_timers_show_bfg",          "0", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_rail         = Cvar_Get("cl_demo_item_timers_show_rail",         "0", DIT_CVAR_ARCH);
    /* Additional timed pickups — default on (belong to the same class
     * as armor/powerups: fixed respawn, strategically valuable). */
    cl_demo_item_timers_show_megahealth   = Cvar_Get("cl_demo_item_timers_show_megahealth",   "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_power_screen = Cvar_Get("cl_demo_item_timers_show_power_screen", "1", DIT_CVAR_ARCH);
    cl_demo_item_timers_show_power_shield = Cvar_Get("cl_demo_item_timers_show_power_shield", "1", DIT_CVAR_ARCH);

    /* Adaptive colour toggle — off by default so current visuals
     * stay identical for users who don't opt in. */
    cl_demo_item_timers_adaptive_colors =
        Cvar_Get("cl_demo_item_timers_adaptive_colors", "0", DIT_CVAR_ARCH);

    /* Per-item manual colour overrides. Default "inherit" means the
     * legacy colour for that draw path; raw `#RRGGBB` for explicit. */
    cl_dit_armor_jacket_text_color  = Cvar_Get("cl_demo_item_timers_armor_jacket_text_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_armor_jacket_ring_color  = Cvar_Get("cl_demo_item_timers_armor_jacket_ring_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_armor_combat_text_color  = Cvar_Get("cl_demo_item_timers_armor_combat_text_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_armor_combat_ring_color  = Cvar_Get("cl_demo_item_timers_armor_combat_ring_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_armor_body_text_color    = Cvar_Get("cl_demo_item_timers_armor_body_text_color",    "inherit", DIT_CVAR_ARCH);
    cl_dit_armor_body_ring_color    = Cvar_Get("cl_demo_item_timers_armor_body_ring_color",    "inherit", DIT_CVAR_ARCH);
    cl_dit_quad_text_color          = Cvar_Get("cl_demo_item_timers_quad_text_color",          "inherit", DIT_CVAR_ARCH);
    cl_dit_quad_ring_color          = Cvar_Get("cl_demo_item_timers_quad_ring_color",          "inherit", DIT_CVAR_ARCH);
    cl_dit_invuln_text_color        = Cvar_Get("cl_demo_item_timers_invuln_text_color",        "inherit", DIT_CVAR_ARCH);
    cl_dit_invuln_ring_color        = Cvar_Get("cl_demo_item_timers_invuln_ring_color",        "inherit", DIT_CVAR_ARCH);
    cl_dit_silencer_text_color      = Cvar_Get("cl_demo_item_timers_silencer_text_color",      "inherit", DIT_CVAR_ARCH);
    cl_dit_silencer_ring_color      = Cvar_Get("cl_demo_item_timers_silencer_ring_color",      "inherit", DIT_CVAR_ARCH);
    cl_dit_breather_text_color      = Cvar_Get("cl_demo_item_timers_breather_text_color",      "inherit", DIT_CVAR_ARCH);
    cl_dit_breather_ring_color      = Cvar_Get("cl_demo_item_timers_breather_ring_color",      "inherit", DIT_CVAR_ARCH);
    cl_dit_enviro_text_color        = Cvar_Get("cl_demo_item_timers_enviro_text_color",        "inherit", DIT_CVAR_ARCH);
    cl_dit_enviro_ring_color        = Cvar_Get("cl_demo_item_timers_enviro_ring_color",        "inherit", DIT_CVAR_ARCH);
    cl_dit_adrenal_text_color       = Cvar_Get("cl_demo_item_timers_adrenal_text_color",       "inherit", DIT_CVAR_ARCH);
    cl_dit_adrenal_ring_color       = Cvar_Get("cl_demo_item_timers_adrenal_ring_color",       "inherit", DIT_CVAR_ARCH);
    cl_dit_rl_text_color            = Cvar_Get("cl_demo_item_timers_rocket_launcher_text_color", "inherit", DIT_CVAR_ARCH);
    cl_dit_rl_ring_color            = Cvar_Get("cl_demo_item_timers_rocket_launcher_ring_color", "inherit", DIT_CVAR_ARCH);
    cl_dit_bfg_text_color           = Cvar_Get("cl_demo_item_timers_bfg_text_color",           "inherit", DIT_CVAR_ARCH);
    cl_dit_bfg_ring_color           = Cvar_Get("cl_demo_item_timers_bfg_ring_color",           "inherit", DIT_CVAR_ARCH);
    cl_dit_rail_text_color          = Cvar_Get("cl_demo_item_timers_railgun_text_color",       "inherit", DIT_CVAR_ARCH);
    cl_dit_rail_ring_color          = Cvar_Get("cl_demo_item_timers_railgun_ring_color",       "inherit", DIT_CVAR_ARCH);
    cl_dit_megahealth_text_color    = Cvar_Get("cl_demo_item_timers_megahealth_text_color",    "inherit", DIT_CVAR_ARCH);
    cl_dit_megahealth_ring_color    = Cvar_Get("cl_demo_item_timers_megahealth_ring_color",    "inherit", DIT_CVAR_ARCH);
    cl_dit_power_screen_text_color  = Cvar_Get("cl_demo_item_timers_power_screen_text_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_power_screen_ring_color  = Cvar_Get("cl_demo_item_timers_power_screen_ring_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_power_shield_text_color  = Cvar_Get("cl_demo_item_timers_power_shield_text_color",  "inherit", DIT_CVAR_ARCH);
    cl_dit_power_shield_ring_color  = Cvar_Get("cl_demo_item_timers_power_shield_ring_color",  "inherit", DIT_CVAR_ARCH);
}

void DIT_Shutdown(void)
{
    memset(&s, 0, sizeof(s));
}

void DIT_OnScanStart(void)
{
    memset(&s, 0, sizeof(s));
    s.filled = false;
}

// The pre-scan is immutable. Ignore old pickup cycles after a seek instead
// of erasing the future transitions needed by the next real pickup.
static int seek_ms = -1;
static bool dm_clock_valid;

void CL_ResetDemoTimers(int mvd_frame)
{
    LiveIT_OnSeek();
    dm_clock_valid = false;
    seek_ms = mvd_frame > 0 ? (mvd_frame - 1) * BASE_FRAMETIME : cl.servertime;
}

void DIT_OnDemoEnd(void)
{
    seek_ms = -1;
    dm_clock_valid = false;
    /* Drop all scan data on demo end.  Leaving it around would let a
     * subsequent live game render respawn predictions for the previous
     * demo's item anchors — that would be a cheat in multiplayer. */
    memset(&s, 0, sizeof(s));
}

void DIT_OnItemState(void *ud, const void *ev_opaque)
{
    (void)ud;
    if (!ev_opaque) return;

    const mvd_analytics_item_state_t *ev =
        (const mvd_analytics_item_state_t *)ev_opaque;

    /* Map mvd_item_kind_t → dit_item_kind_t (1:1 by value). */
    dit_item_kind_t kind = (dit_item_kind_t)(int)ev->kind;
    if (kind == DIT_KIND_NONE) return;

    int idx = find_item_by_ent(ev->entity_num);
    if (idx < 0) {
        idx = alloc_item(ev->entity_num, kind, ev->model);
        if (idx < 0) return;  /* storage full */
    }

    dit_item_t *it = &s.items[idx];

    /* Latch anchor on first visible appearance. */
    if (ev->visible && !it->anchor_set) {
        VectorCopy(ev->origin, it->anchor);
        it->anchor_set = true;
    }

    /* Append event. */
    bool was_first_event = (it->ev_count == 0);
    if (it->ev_count < DIT_MAX_EVT_PER_ITEM) {
        dit_ev_t *e       = &it->events[it->ev_count++];
        e->servertime_ms  = ev->servertime_ms;
        e->visible        = ev->visible;
    } else {
        it->ev_truncated = true;
    }

    /* Track earliest first-visible timestamp across the whole scan
     * so we can distinguish real map spawns (visible from frame 1)
     * from drops (first visible mid-match). */
    if (was_first_event && ev->visible) {
        if (!s.earliest_first_vis_set ||
            ev->servertime_ms < s.earliest_first_vis_ms) {
            s.earliest_first_vis_ms  = ev->servertime_ms;
            s.earliest_first_vis_set = true;
        }
    }

    /* Keep interval estimate up to date after every hidden→visible
     * transition so we have usable data as soon as possible. */
    if (ev->visible)
        recompute_interval(it);

    s.filled = true;
}

/* ---- pickup synthesis -------------------------------------------------- */

/* Find an existing cluster matching (subtype, origin within radius)
 * or allocate a new one. Returns -1 if storage is full. */
static int dit_synth_find_or_alloc(dit_subtype_t st, const vec3_t origin)
{
    /* First pass — find matching cluster. */
    for (int i = 0; i < s.synth_count; i++) {
        dit_synth_cluster_t *c = &s.synth[i];
        if (!c->valid) continue;
        if (c->subtype != st) continue;
        vec3_t d;
        VectorSubtract(origin, c->anchor, d);
        if (VectorLength(d) <= DIT_SYNTH_CLUSTER_RADIUS)
            return i;
    }
    /* Allocate a new cluster. */
    if (s.synth_count >= DIT_MAX_SYNTH_CLUSTERS) {
        s.synth_truncated = true;
        return -1;
    }
    int idx = s.synth_count++;
    dit_synth_cluster_t *c = &s.synth[idx];
    memset(c, 0, sizeof(*c));
    c->valid   = true;
    c->subtype = st;
    /* anchor and anchor_count stay zero — DIT_OnPickupSynth() will
     * write the first sample directly through its running-mean
     * formula (w=1/1=1.0 on the first iteration). Pre-seeding the
     * anchor here would double-count the first sample on the next
     * pickup (n→2 with prior anchor==origin1 + origin1*0.5 +
     * origin2*0.5 biases toward origin1). */
    return idx;
}

/* True when a real-entity item already covers `(subtype, origin)`
 * within the synth cluster radius — synth output suppressed there
 * to avoid duplicates. Only counts non-drop real items. */
static bool dit_real_covers_synth(dit_subtype_t st, const vec3_t synth_anchor)
{
    for (int i = 0; i < s.item_count; i++) {
        dit_item_t *it = &s.items[i];
        if (!it->valid || !it->anchor_set) continue;
        if ((dit_subtype_t)it->subtype != st) continue;
        if (dit_is_drop(it)) continue;
        vec3_t d;
        VectorSubtract(synth_anchor, it->anchor, d);
        if (VectorLength(d) <= DIT_SYNTH_CLUSTER_RADIUS)
            return true;
    }
    return false;
}

/* Median of inter-pickup gaps in the cluster — the respawn estimate.
 * Returns 0 if not enough data. */
static int dit_synth_interval_ms(const dit_synth_cluster_t *c)
{
    if (c->pickup_time_count < 3) return 0;
    int gaps[DIT_SYNTH_PICKUP_TIMES];
    int n = c->pickup_time_count - 1;
    for (int i = 0; i < n; i++) {
        gaps[i] = c->pickup_times[i + 1] - c->pickup_times[i];
        if (gaps[i] < 0) gaps[i] = 0;
    }
    /* Insertion sort — n is small (≤31). */
    for (int i = 1; i < n; i++) {
        int v = gaps[i], j = i - 1;
        while (j >= 0 && gaps[j] > v) { gaps[j + 1] = gaps[j]; j--; }
        gaps[j + 1] = v;
    }
    int median = gaps[n / 2];
    /* Sanity floor — avoid 0-interval items rendering weird. */
    if (median < 1000) return 0;
    return median;
}

/* Highest pickup count across all clusters of the given subtype. Used
 * by the dropped-weapon filter: real spawn points accumulate pickups
 * many times over a demo while one-off dropped-weapon pickups have
 * just 1-2 events scattered across the map. Comparing against the
 * subtype's top cluster lets the filter scale with demo length and
 * play intensity. */
static int dit_synth_max_pickups_for_subtype(dit_subtype_t st)
{
    int best = 0;
    for (int i = 0; i < s.synth_count; i++) {
        const dit_synth_cluster_t *c = &s.synth[i];
        if (!c->valid || c->subtype != st) continue;
        if (c->pickup_time_count > best) best = c->pickup_time_count;
    }
    return best;
}

/* True for synth clusters that look like dropped-weapon noise rather
 * than real map spawn points: 1-2 stray pickups scattered around the
 * map (player died with the weapon → another player picked it up at
 * the death location). Real spawn points pile up dozens of pickups
 * at the same anchor over the course of a demo. Threshold: keep
 * clusters with at least max(4, top/3) pickups for the subtype. */
static bool dit_synth_is_dropped_noise(const dit_synth_cluster_t *c)
{
    int top = dit_synth_max_pickups_for_subtype(c->subtype);
    /* Floor of 4 keeps very-short demos from over-rejecting; the
     * top/3 rule scales with longer demos where a real spawn might
     * have 30+ pickups. */
    int min_keep = top / 3;
    if (min_keep < 4) min_keep = 4;
    return c->pickup_time_count < min_keep;
}

/* Time of last pickup observed in this cluster. */
static int dit_synth_last_pickup_ms(const dit_synth_cluster_t *c)
{
    if (c->pickup_time_count == 0) return 0;
    return c->pickup_times[c->pickup_time_count - 1];
}

void DIT_OnPickupSynth(const char *item_text, const vec3_t origin,
                       int servertime_ms)
{
    dit_subtype_t st = dit_classify_subtype_text(item_text);
    if (st == DIT_SUB_NONE) return;
    if (!origin) return;

    int idx = dit_synth_find_or_alloc(st, origin);
    if (idx < 0) return;
    dit_synth_cluster_t *c = &s.synth[idx];

    /* Update running anchor average — keeps the cluster centroid
     * stable as more pickups land at slightly different player
     * positions around the same item spawn point. */
    c->anchor_count++;
    float w = 1.0f / (float)c->anchor_count;
    c->anchor[0] = c->anchor[0] * (1.0f - w) + origin[0] * w;
    c->anchor[1] = c->anchor[1] * (1.0f - w) + origin[1] * w;
    c->anchor[2] = c->anchor[2] * (1.0f - w) + origin[2] * w;

    /* Append pickup time (FIFO ring with truncation flag). */
    if (c->pickup_time_count < DIT_SYNTH_PICKUP_TIMES) {
        c->pickup_times[c->pickup_time_count++] = servertime_ms;
    } else {
        c->pickup_times_truncated = true;
        /* Slide window forward — drop the oldest sample so the
         * median stays representative of the recent regime. */
        memmove(&c->pickup_times[0], &c->pickup_times[1],
                sizeof(c->pickup_times[0]) * (DIT_SYNTH_PICKUP_TIMES - 1));
        c->pickup_times[DIT_SYNTH_PICKUP_TIMES - 1] = servertime_ms;
    }

    s.filled = true;
}

bool DIT_GetItemInfos(int servertime_ms,
                      dit_item_info_t *out, int max_out, int *count_out)
{
    if (count_out) *count_out = 0;
    if (!s.filled || (s.item_count == 0 && s.synth_count == 0))
        return false;

    int n = 0;
    for (int i = 0; i < s.item_count && n < max_out; i++) {
        dit_item_t *it = &s.items[i];
        if (!it->valid || !it->anchor_set) continue;
        /* Filter dropped weapons — entities whose first-visible
         * event is significantly later than the earliest one in
         * the scan.  A real map spawn appears at frame 1; a drop
         * from a dead player appears mid-match. */
        if (dit_is_drop(it)) continue;

        dit_item_info_t *info = &out[n++];
        info->entity_num = it->entity_num;
        info->kind       = it->kind;
        info->subtype    = it->subtype;
        VectorCopy(it->anchor, info->anchor);
        /* Full configstring path — R_RegisterModel uses this. */
        Q_strlcpy(info->model_full, it->model, sizeof(info->model_full));
        /* Short fragment for debug/UI labels. */
        const char *slash = strrchr(it->model, '/');
        if (slash && slash[1])
            Q_strlcpy(info->model, slash + 1, sizeof(info->model));
        else
            Q_strlcpy(info->model, it->model, sizeof(info->model));

        /* Determine current state by walking events up to servertime_ms. */
        int last_ev_idx = -1;
        for (int k = 0; k < it->ev_count; k++) {
            if (it->events[k].servertime_ms <= servertime_ms)
                last_ev_idx = k;
            else
                break;
        }

        if (seek_ms >= 0 && (last_ev_idx < 0 || it->events[last_ev_idx].servertime_ms <= seek_ms ||
            (it->events[last_ev_idx].visible && (last_ev_idx == 0 ||
             it->events[last_ev_idx-1].servertime_ms <= seek_ms)))) {
            n--;
            continue;
        }
        if (last_ev_idx < 0) {
            /* Servertime is BEFORE any observed event for this item.
             * Pre-scan knows when the first transition happens — use
             * its polarity to figure out the state at servertime_ms:
             *
             *   first event = VISIBLE (item appeared / respawned)
             *     → state before was HIDDEN. Recorder joined after a
             *     take and we know exactly when the next respawn
             *     lands; show a countdown to it.  Mega Health on
             *     q2duel1 is the canonical case (fv=59.2s).
             *
             *   first event = HIDDEN (item taken)
             *     → state before was VISIBLE since map start. The
             *     real model is rendered by the engine; show "ready". */
            if (it->ev_count > 0 && it->events[0].visible) {
                info->is_ready        = false;
                info->countdown_known = true;
                info->countdown_ms    = it->events[0].servertime_ms - servertime_ms;
                if (info->countdown_ms < 0) info->countdown_ms = 0;
            } else {
                info->is_ready        = true;
                info->countdown_known = false;
                info->countdown_ms    = 0;
            }
            continue;
        }

        dit_ev_t *last_ev = &it->events[last_ev_idx];

        if (last_ev->visible) {
            /* Item is ready. */
            info->is_ready        = true;
            info->countdown_known = false;
            info->countdown_ms    = 0;
        } else {
            /* Item was taken at last_ev->servertime_ms. */
            info->is_ready = false;

            /* Look for the next visible event after servertime_ms. */
            int next_vis_ms = -1;
            for (int k = last_ev_idx + 1; k < it->ev_count; k++) {
                if (it->events[k].visible &&
                    it->events[k].servertime_ms > servertime_ms) {
                    next_vis_ms = it->events[k].servertime_ms;
                    break;
                }
            }

            if (next_vis_ms >= 0) {
                /* Future respawn is in the scan data — exact countdown. */
                info->countdown_known = true;
                info->countdown_ms    = next_vis_ms - servertime_ms;
            } else if (it->respawn_interval_ms > 0) {
                /* Predict from last observed interval. */
                int predicted = last_ev->servertime_ms + it->respawn_interval_ms;
                if (predicted > servertime_ms) {
                    info->countdown_known = true;
                    info->countdown_ms    = predicted - servertime_ms;
                } else {
                    /* Should have respawned but no scan data — unknown. */
                    info->countdown_known = false;
                    info->countdown_ms    = 0;
                }
            } else {
                /* No interval data yet. */
                info->countdown_known = false;
                info->countdown_ms    = 0;
            }
        }
    }

    /* Q2PRO-X: append synthesized items for clusters whose
     * (subtype, location) is NOT already covered by a real entity.
     * Synth entries get negative entity_num so the strip / world
     * draw paths don't confuse them with real ones in any caches. */
    for (int i = 0; i < s.synth_count && n < max_out; i++) {
        dit_synth_cluster_t *c = &s.synth[i];
        if (!c->valid) continue;
        /* Need at least 3 pickup samples — below that the median
         * interval is unreliable. */
        if (c->pickup_time_count < 3) continue;
        /* Filter out dropped-weapon noise clusters — 1-2 stray
         * pickups scattered far from real spawn points. */
        if (dit_synth_is_dropped_noise(c)) continue;
        if (dit_real_covers_synth(c->subtype, c->anchor)) continue;

        int interval = dit_synth_interval_ms(c);
        if (interval <= 0) continue;

        dit_item_info_t *info = &out[n++];
        info->entity_num = -1 - i;   /* synth marker */
        info->kind       = (int)dit_subtype_to_kind(c->subtype);
        info->subtype    = (int)c->subtype;
        VectorCopy(c->anchor, info->anchor);
        /* Canonical model path so 3D ghost rendering can still
         * register the model.  Short label for debug. */
        const char *mp = dit_subtype_model_path(c->subtype);
        Q_strlcpy(info->model_full, mp, sizeof(info->model_full));
        const char *slash = strrchr(mp, '/');
        if (slash && slash[1])
            Q_strlcpy(info->model, slash + 1, sizeof(info->model));
        else
            Q_strlcpy(info->model, mp, sizeof(info->model));

        /* Lifecycle prediction: each pickup is a "taken" event.
         * Walk pickup_times[] (sorted ascending) to find the most
         * recent pickup at-or-before servertime_ms — that's the
         * one whose respawn cycle we're currently inside. Using
         * just the cluster's last_pickup would mis-classify the
         * state whenever the user scrubs the demo to a time earlier
         * than the last observed pickup. */
        int prev_pickup = -1;
        for (int k = 0; k < c->pickup_time_count; k++) {
            if (c->pickup_times[k] <= servertime_ms)
                prev_pickup = c->pickup_times[k];
            else
                break;
        }

        if (seek_ms >= 0 && prev_pickup <= seek_ms) {
            n--;
            continue;
        }
        if (prev_pickup < 0) {
            /* Servertime is BEFORE any observed pickup for this
             * cluster — item must be in initial spawned state. */
            info->is_ready        = true;
            info->countdown_known = false;
            info->countdown_ms    = 0;
        } else {
            int predicted_respawn = prev_pickup + interval;
            if (servertime_ms >= predicted_respawn) {
                /* Past the predicted respawn for the most recent
                 * observed taken-event — item is ready. */
                info->is_ready        = true;
                info->countdown_known = false;
                info->countdown_ms    = 0;
            } else {
                info->is_ready        = false;
                info->countdown_known = true;
                info->countdown_ms    = predicted_respawn - servertime_ms;
            }
        }
    }

    if (count_out) *count_out = n;
    return n > 0;
}

int DIT_ItemCount(void)
{
    return s.item_count;
}

bool DIT_SubtypeEnabled(int subtype)
{
    return dit_subtype_enabled((dit_subtype_t)subtype);
}

int DIT_GetDisplayServertime(void)
{
    /* Primary time source for MVD playback is the demo framenum via
     * MVD_GetDemoStatus — NOT cl.servertime.  cl.servertime is
     * reset on seek (cl.serverdelta updates when the MVD broadcast
     * rewinds/fast-forwards), so any formula based on cl.servertime
     * would think the user was still near the demo start after a
     * scrub to 8:00.  Same pattern used by mvd_nextfrag.c's
     * nf_current_demo_ms() — see the comment there.
     *
     * For .dm2 direct playback MVD_GetDemoStatus returns false;
     * fall back to cl.servertime there.
     *
     * Pause handling: during MVD pause `mvd->state == MVD_WAITING`
     * and the framenum stops advancing, so raw framenum-based time
     * freezes naturally.  No accumulator needed for MVD pause.
     * For DM2 pause we still need the pause check since
     * cl.servertime doesn't freeze there. */
    int framenum = 0;
    bool mvd_playing = MVD_GetDemoStatus(NULL, NULL, &framenum);
    int cur;
    if (mvd_playing)
        return max(0, framenum - 1) * BASE_FRAMETIME;
    cur = cl.servertime;

    /* DM2-only extra pause handling: cl.servertime may keep ticking
     * even when cls.demo.paused is set (client-side interpolation).
     * MVD doesn't need this because framenum itself freezes. */
    static int  last_src_ms = 0;
    static int  accum_ms    = 0;

    bool paused = cls.demo.paused ||
        (sv_paused && sv_paused->integer && cl_paused && cl_paused->integer);

    // Rebase before checking pause, including backward seeks while frozen.
    if (!dm_clock_valid) {
        accum_ms    = cur;
        last_src_ms = cur;
        dm_clock_valid = true;
        return accum_ms;
    }

    if (paused) {
        last_src_ms = cur;
        return accum_ms;
    }

    int delta = cur - last_src_ms;
    last_src_ms = cur;

    /* Seek detection for DM2 path only; MVD path already uses
     * seek-authoritative framenum so large deltas there are real
     * forward progress (e.g. scrub) which we want to follow. */
    if (delta < 0 || delta > 1500)
        accum_ms = cur;
    else if (delta > 0)
        accum_ms += delta;

    return accum_ms;
}

bool DIT_ItemsTruncated(void)
{
    return s.items_truncated;
}

/* Short human-readable name for a subtype id — for diagnostic output
 * and the drop-filter reason field in DIT_PrintInfo. */
static const char *dit_subtype_name(dit_subtype_t st)
{
    switch (st) {
    case DIT_SUB_NONE:         return "(none)";
    case DIT_SUB_ARMOR_GREEN:  return "armor_green";
    case DIT_SUB_ARMOR_YELLOW: return "armor_yellow";
    case DIT_SUB_ARMOR_RED:    return "armor_red";
    case DIT_SUB_QUAD:         return "quad";
    case DIT_SUB_INVULN:       return "invuln";
    case DIT_SUB_SILENCER:     return "silencer";
    case DIT_SUB_BREATHER:     return "breather";
    case DIT_SUB_ENVIRO:       return "enviro";
    case DIT_SUB_ADRENAL:      return "adrenal";
    case DIT_SUB_RL:           return "rocket_launcher";
    case DIT_SUB_BFG:          return "bfg";
    case DIT_SUB_RAIL:         return "railgun";
    case DIT_SUB_MEGA_HEALTH:  return "mega_health";
    case DIT_SUB_POWER_SCREEN: return "power_screen";
    case DIT_SUB_POWER_SHIELD: return "power_shield";
    }
    return "?";
}

void DIT_PrintInfo(void)
{
    /* Don't expose scan data outside active demo playback — that
     * state may describe a map the user is about to play on live. */
    if (!Q2PROX_DemoVisualActive()) {
        Com_Printf("demo_item_timers_info: no active demo playback.\n");
        return;
    }
    /* Demo format / MVD scan source — important diagnostic for cases
     * where the user expected timers on a .dm2 (no MVD pre-scan, no
     * data) versus a .mvd2 (full pre-scan available). */
    bool mvd_active = MVD_IsDemoPlaying();
    Com_Printf("demo_item_timers: format=%s\n",
               mvd_active ? "mvd2 (pre-scan)"
                          : "dm2 (single-POV, NO timer pre-scan)");
    if (!s.filled || (s.item_count == 0 && s.synth_count == 0)) {
        Com_Printf("demo_item_timers: no data%s\n",
                   mvd_active
                       ? " (try demo_analytics_rescan)"
                       : " — .dm2 demos do not feed the timer cache.");
        return;
    }
    /* Drop-filter context: an item's first-visible event must be no
     * later than `earliest + DIT_DROP_THRESHOLD_MS` to be treated as
     * a real map spawn. Items first appearing later are heuristically
     * dropped weapons (player picked up + threw). Useful to verify
     * whether a long-respawn item like Mega Health / Red Armor was
     * filtered out as "DROP" because its first cycle landed past the
     * cutoff (e.g. a recorder who joined mid-match). */
    Com_Printf("demo_item_timers: %d item(s)%s   earliest_first_vis=%dms  drop_cutoff=%dms (earliest+%d)\n",
               s.item_count, s.items_truncated ? " [truncated]" : "",
               s.earliest_first_vis_set ? s.earliest_first_vis_ms : -1,
               s.earliest_first_vis_set
                   ? s.earliest_first_vis_ms + DIT_DROP_THRESHOLD_MS : -1,
               DIT_DROP_THRESHOLD_MS);
    for (int i = 0; i < s.item_count; i++) {
        dit_item_t *it = &s.items[i];
        if (!it->valid) continue;
        bool en   = dit_subtype_enabled((dit_subtype_t)it->subtype);
        bool drop = dit_is_drop(it);
        int  fv   = (it->ev_count > 0 && it->events[0].visible)
                    ? it->events[0].servertime_ms : -1;
        Com_Printf("  [%3d] ent=%-4d kind=%d sub=%-14s %s%s events=%-3d%s interval=%dms  fv=%dms  anchor=(%.0f,%.0f,%.0f)  %s\n",
                   i, it->entity_num, (int)it->kind,
                   dit_subtype_name((dit_subtype_t)it->subtype),
                   en ? "[shown]" : "[hidden:toggle-off]",
                   drop ? " [DROP-filter]" : "",
                   it->ev_count, it->ev_truncated ? "!" : " ",
                   it->respawn_interval_ms, fv,
                   it->anchor[0], it->anchor[1], it->anchor[2],
                   it->model);
    }
    /* Pickup-synthesis clusters — virtual items derived from
     * STAT_PICKUP_STRING events when the .mvd2 stream didn't
     * deliver the real entity. Each row shows the cluster's
     * subtype, anchor, observed interval, and whether a real
     * entity already covers the same (subtype, location) so
     * the synth output is suppressed. */
    if (s.synth_count > 0) {
        Com_Printf("demo_item_timers: %d synth cluster(s)%s\n",
                   s.synth_count, s.synth_truncated ? " [truncated]" : "");
        for (int i = 0; i < s.synth_count; i++) {
            dit_synth_cluster_t *c = &s.synth[i];
            if (!c->valid) continue;
            int interval = dit_synth_interval_ms(c);
            int last_pk  = dit_synth_last_pickup_ms(c);
            bool covered = dit_real_covers_synth(c->subtype, c->anchor);
            bool en      = dit_subtype_enabled(c->subtype);
            bool noise   = dit_synth_is_dropped_noise(c);
            int  top     = dit_synth_max_pickups_for_subtype(c->subtype);
            const char *status =
                covered ? "[COVERED-by-real]"
                : noise ? "[DROP-NOISE]"
                : "[ACTIVE]";
            Com_Printf("  S[%2d] sub=%-14s %s pickups=%-3d%s (top=%d) interval=%dms  last=%dms  anchor=(%.0f,%.0f,%.0f)  %s\n",
                       i,
                       dit_subtype_name(c->subtype),
                       en ? "[shown]" : "[hidden:toggle-off]",
                       c->pickup_time_count,
                       c->pickup_times_truncated ? "!" : " ",
                       top,
                       interval, last_pk,
                       c->anchor[0], c->anchor[1], c->anchor[2],
                       status);
        }
    }
}

/* ---- world overlay --------------------------------------------------------
 *
 * Called from CL_AddEntities (3D entity phase).
 * Adds a translucent ghost of the item's own model at each waiting
 * item's anchor position.  Ready items are skipped — the server
 * already draws the real model when the item is available.
 * -------------------------------------------------------------------------*/

/* ---- adaptive / manual colour resolver ----------------------------------- */

/* Map a private subtype to the visibility highlight class used for
 * adaptive colour mode. All powerups share VI_POWERUP — the highlight
 * system has one generic class for that group; per-powerup distinction
 * is reachable through the manual per-item cvars. */
static vis_item_class_t dit_subtype_to_vis_class(dit_subtype_t st)
{
    switch (st) {
    case DIT_SUB_ARMOR_GREEN:  return VI_ARMOR_JACKET;
    case DIT_SUB_ARMOR_YELLOW: return VI_ARMOR_COMBAT;
    case DIT_SUB_ARMOR_RED:    return VI_ARMOR_BODY;
    case DIT_SUB_QUAD:
    case DIT_SUB_INVULN:
    case DIT_SUB_SILENCER:
    case DIT_SUB_BREATHER:
    case DIT_SUB_ENVIRO:
    case DIT_SUB_ADRENAL:       return VI_POWERUP;
    case DIT_SUB_RL:            return VI_WEAPON_ROCKET;
    case DIT_SUB_BFG:           return VI_WEAPON_BFG;
    case DIT_SUB_RAIL:          return VI_WEAPON_RAILGUN;
    case DIT_SUB_MEGA_HEALTH:   return VI_HEALTH_MEGA;
    case DIT_SUB_POWER_SCREEN:  return VI_ARMOR_SCREEN;
    case DIT_SUB_POWER_SHIELD:  return VI_ARMOR_SHIELD;
    default:                    return VI_NONE;
    }
}

/* Per-subtype manual cvar pair. NULL pair means "no manual override
 * available for this subtype" — fall straight through to legacy. */
static void dit_subtype_manual_pair(dit_subtype_t st,
                                    cvar_t **out_text, cvar_t **out_ring)
{
    *out_text = NULL;
    *out_ring = NULL;
    switch (st) {
    case DIT_SUB_ARMOR_GREEN:  *out_text = cl_dit_armor_jacket_text_color;  *out_ring = cl_dit_armor_jacket_ring_color;  break;
    case DIT_SUB_ARMOR_YELLOW: *out_text = cl_dit_armor_combat_text_color;  *out_ring = cl_dit_armor_combat_ring_color;  break;
    case DIT_SUB_ARMOR_RED:    *out_text = cl_dit_armor_body_text_color;    *out_ring = cl_dit_armor_body_ring_color;    break;
    case DIT_SUB_QUAD:         *out_text = cl_dit_quad_text_color;          *out_ring = cl_dit_quad_ring_color;          break;
    case DIT_SUB_INVULN:       *out_text = cl_dit_invuln_text_color;        *out_ring = cl_dit_invuln_ring_color;        break;
    case DIT_SUB_SILENCER:     *out_text = cl_dit_silencer_text_color;      *out_ring = cl_dit_silencer_ring_color;      break;
    case DIT_SUB_BREATHER:     *out_text = cl_dit_breather_text_color;      *out_ring = cl_dit_breather_ring_color;      break;
    case DIT_SUB_ENVIRO:       *out_text = cl_dit_enviro_text_color;        *out_ring = cl_dit_enviro_ring_color;        break;
    case DIT_SUB_ADRENAL:      *out_text = cl_dit_adrenal_text_color;       *out_ring = cl_dit_adrenal_ring_color;       break;
    case DIT_SUB_RL:           *out_text = cl_dit_rl_text_color;            *out_ring = cl_dit_rl_ring_color;            break;
    case DIT_SUB_BFG:          *out_text = cl_dit_bfg_text_color;           *out_ring = cl_dit_bfg_ring_color;           break;
    case DIT_SUB_RAIL:         *out_text = cl_dit_rail_text_color;          *out_ring = cl_dit_rail_ring_color;          break;
    case DIT_SUB_MEGA_HEALTH:  *out_text = cl_dit_megahealth_text_color;    *out_ring = cl_dit_megahealth_ring_color;    break;
    case DIT_SUB_POWER_SCREEN: *out_text = cl_dit_power_screen_text_color;  *out_ring = cl_dit_power_screen_ring_color;  break;
    case DIT_SUB_POWER_SHIELD: *out_text = cl_dit_power_shield_text_color;  *out_ring = cl_dit_power_shield_ring_color;  break;
    default: break;
    }
}

/* True if a manual colour cvar holds a non-`inherit` value. */
static bool dit_manual_active(const cvar_t *c)
{
    if (!c || !c->string[0]) return false;
    if (Q_stricmp(c->string, "inherit") == 0) return false;
    return true;
}

/* Replace alpha (highest byte in canonical MakeColor encoding) on a
 * caller-supplied RGBA value while preserving its R/G/B bytes. */
static inline uint32_t dit_set_alpha(uint32_t rgba, uint8_t alpha)
{
    return (rgba & 0x00FFFFFFu) | ((uint32_t)alpha << 24);
}

bool DIT_GetSubtypeDrawColors(int subtype,
                              uint8_t alpha,
                              uint32_t legacy_text_rgba,
                              uint32_t legacy_ring_rgba,
                              uint32_t *out_text_rgba,
                              uint32_t *out_ring_rgba)
{
    if (!out_text_rgba || !out_ring_rgba) return false;

    /* Legacy colours passed in are already canonical MakeColor
     * encoding (a<<24 | b<<16 | g<<8 | r on little-endian). Caller
     * may have pre-baked an alpha; we always honour the new one. */
    uint32_t text_final = dit_set_alpha(legacy_text_rgba, alpha);
    uint32_t ring_final = dit_set_alpha(legacy_ring_rgba, alpha);

    dit_subtype_t st = (dit_subtype_t)subtype;

    /* Priority 1: adaptive mode pulls from highlight palette. */
    bool adaptive = cl_demo_item_timers_adaptive_colors &&
                    cl_demo_item_timers_adaptive_colors->integer != 0;
    if (adaptive) {
        vis_item_class_t cls = dit_subtype_to_vis_class(st);
        color_t c;
        if (cls != VI_NONE && VI_GetItemClassColor(cls, &c)) {
            /* SCR_ParseColor / VI cache stores R,G,B,A in u8[0..3].
             * MakeColor(R,G,B,A) gives the canonical RGBA encoding. */
            uint32_t adp = MakeColor(c.u8[0], c.u8[1], c.u8[2], alpha);
            *out_text_rgba = adp;
            *out_ring_rgba = adp;
            return true;
        }
        /* Adaptive on but no class — fall through to manual/legacy. */
    }

    /* Priority 2 / 3: per-role manual override; fall through to legacy. */
    cvar_t *cv_text = NULL, *cv_ring = NULL;
    dit_subtype_manual_pair(st, &cv_text, &cv_ring);

    if (dit_manual_active(cv_text)) {
        color_t c = { 0 };
        if (SCR_ParseColor(cv_text->string, &c)) {
            text_final = MakeColor(c.u8[0], c.u8[1], c.u8[2], alpha);
        }
    }
    if (dit_manual_active(cv_ring)) {
        color_t c = { 0 };
        if (SCR_ParseColor(cv_ring->string, &c)) {
            ring_final = MakeColor(c.u8[0], c.u8[1], c.u8[2], alpha);
        }
    }

    *out_text_rgba = text_final;
    *out_ring_rgba = ring_final;
    return true;
}

/* RGBA for each item kind — used for 2D label text and strip accents.
 * armor=gold, powerup=purple, weapon=orange, other=grey.
 *
 * Output is the canonical engine RGBA encoding produced by `MakeColor`
 * — on little-endian, that is `(a<<24)|(b<<16)|(g<<8)|r` (i.e. R in
 * the lowest byte, A in the highest).  This is the format every
 * R_DrawFill32 / R_SetColor / U32_* constant in the engine uses. */
static uint32_t dit_kind_color(dit_item_kind_t kind, uint8_t alpha)
{
    uint8_t r, g, b;
    switch (kind) {
    case DIT_KIND_ARMOR:   r = 0xff; g = 0xd7; b = 0x00; break;  /* gold   */
    case DIT_KIND_HEALTH:  r = 0x22; g = 0xff; b = 0x44; break;  /* green  */
    case DIT_KIND_POWERUP: r = 0xcc; g = 0x44; b = 0xff; break;  /* purple */
    case DIT_KIND_WEAPON:  r = 0xff; g = 0x88; b = 0x00; break;  /* orange */
    default:               r = 0xaa; g = 0xaa; b = 0xaa; break;
    }
    return MakeColor(r, g, b, alpha);
}

void DIT_AddWorldOverlays(void)
{
    int mode = cl_demo_item_timers_world
             ? cl_demo_item_timers_world->integer : 0;
    /* World layer: mode 1 (world only) or 3 (both). */
    if (mode != 1 && mode != 3) return;
    /* Demo-playback only — canonical predicate covers .dm2 and .mvd2. */
    if (!Q2PROX_DemoVisualActive()) return;
    if (!s.filled || (s.item_count == 0 && s.synth_count == 0)) return;
    if (cls.state != ca_active) return;

    float alpha_base = cl_demo_item_timers_world_alpha
                     ? cl_demo_item_timers_world_alpha->value : 0.4f;
    if (alpha_base <= 0.0f) return;
    float scale_mult = cl_demo_item_timers_world_scale
                     ? cl_demo_item_timers_world_scale->value : 1.0f;
    if (scale_mult <= 0.0f) scale_mult = 1.0f;

    /* Pause-aware: freeze on demo pause so countdowns don't roll
     * past their `next_visible` event while the demo is stopped. */
    int now_ms = DIT_GetDisplayServertime();

    /* Slow Z bob so ghosts are distinguishable from real static items. */
    float bob = sinf(cls.realtime * 0.002f) * 3.0f;

    for (int i = 0; i < s.item_count; i++) {
        dit_item_t *it = &s.items[i];
        if (!it->valid || !it->anchor_set) continue;

        /* Filter dropped weapons — timers are only for map spawn
         * points, not for weapons players carry and drop. */
        if (dit_is_drop(it)) continue;

        /* Filter by per-subtype toggle. */
        if (!dit_subtype_enabled((dit_subtype_t)it->subtype)) continue;

        /* Walk events to find current state at now_ms (inline — cheaper
         * than calling DIT_GetItemInfos and matching back). */
        int last_ev_idx = -1;
        for (int k = 0; k < it->ev_count; k++) {
            if (it->events[k].servertime_ms <= now_ms) last_ev_idx = k;
            else break;
        }
        /* Decide whether the real game model is currently being
         * rendered by the engine. If yes — skip the ghost (it would
         * stack on top of the real model). If no — render the ghost
         * as a position marker.
         *
         *   last_ev_idx >= 0  → state = events[idx].visible
         *   last_ev_idx == -1 → we're BEFORE the first observed
         *                       event for this item. The first event
         *                       polarity tells us what state was
         *                       active before it: if events[0]
         *                       transitioned to VISIBLE, the item
         *                       was hidden before (recorder PVS gap
         *                       — real model NOT rendered, render
         *                       ghost). If events[0] transitioned
         *                       to HIDDEN, the item was visible
         *                       before (real model rendered, skip
         *                       ghost). */
        if (seek_ms >= 0 && (last_ev_idx < 0 || it->events[last_ev_idx].servertime_ms <= seek_ms))
            continue;
        bool currently_visible;
        if (last_ev_idx >= 0) {
            currently_visible = it->events[last_ev_idx].visible;
        } else {
            currently_visible = !it->events[0].visible;
        }
        if (currently_visible)
            continue;

        qhandle_t mh = R_RegisterModel(it->model);
        if (!mh) continue;

        entity_t ent;
        memset(&ent, 0, sizeof(ent));
        ent.model    = mh;
        VectorCopy(it->anchor, ent.origin);
        ent.origin[2] += bob;
        VectorCopy(ent.origin, ent.oldorigin);
        ent.frame    = 0;
        ent.oldframe = 0;
        ent.backlerp = 0.0f;
        ent.skinnum  = 0;
        ent.alpha    = alpha_base;
        ent.flags    = RF_TRANSLUCENT;
        ent.scale    = scale_mult;
        V_AddEntity(&ent);
    }

    /* Synthesized clusters — same render path, model derived from
     * subtype.  Always emit a ghost when the cluster is real (passes
     * the dropped-noise + interval filters and isn't covered by a
     * real entity). The real game-model isn't on screen for synth
     * items because their entity is outside the recorder's PVS, so
     * showing a ghost in BOTH waiting and ready states gives the
     * user a constant marker of where the spawn point lives. */
    for (int i = 0; i < s.synth_count; i++) {
        dit_synth_cluster_t *c = &s.synth[i];
        if (!c->valid) continue;
        if (c->pickup_time_count < 3) continue;
        if (dit_synth_is_dropped_noise(c)) continue;
        if (!dit_subtype_enabled(c->subtype)) continue;
        if (dit_real_covers_synth(c->subtype, c->anchor)) continue;
        if (seek_ms >= 0) {
            int k = c->pickup_time_count - 1;
            while (k >= 0 && c->pickup_times[k] > now_ms) k--;
            if (k < 0 || c->pickup_times[k] <= seek_ms) continue;
        }

        int interval = dit_synth_interval_ms(c);
        if (interval <= 0) continue;

        const char *mp = dit_subtype_model_path(c->subtype);
        qhandle_t mh = R_RegisterModel(mp);
        if (!mh) continue;

        entity_t ent;
        memset(&ent, 0, sizeof(ent));
        ent.model    = mh;
        VectorCopy(c->anchor, ent.origin);
        ent.origin[2] += bob;
        VectorCopy(ent.origin, ent.oldorigin);
        ent.frame    = 0;
        ent.oldframe = 0;
        ent.backlerp = 0.0f;
        ent.skinnum  = 0;
        ent.alpha    = alpha_base;
        ent.flags    = RF_TRANSLUCENT;
        ent.scale    = scale_mult;
        V_AddEntity(&ent);
    }
}

/* ---- screen label rendering -----------------------------------------------
 *
 * Called from screen.c (2D phase, after R_RenderFrame).
 * Projects item anchor positions to HUD coordinates and draws
 * countdown text.  Requires `cl.refdef` to be populated (i.e.
 * only runs during active 3D rendering).
 * -------------------------------------------------------------------------*/

/* Perspective project world → HUD pixel.  Returns false if behind
 * camera or outside the viewport. */
static bool dit_world_to_hud(const vec3_t world, int hud_w, int hud_h,
                              int *out_x, int *out_y)
{
    vec3_t delta, forward, right, up;
    AngleVectors(cl.refdef.viewangles, forward, right, up);
    VectorSubtract(world, cl.refdef.vieworg, delta);

    float fdot = DotProduct(delta, forward);
    if (fdot <= 0.5f) return false;   /* behind or too close */

    float rdot = DotProduct(delta, right);
    float udot = DotProduct(delta, up);
    float scale = 1.0f / fdot;

    float half_w = tanf(cl.refdef.fov_x * ((float)M_PI / 360.0f));
    float half_h = tanf(cl.refdef.fov_y * ((float)M_PI / 360.0f));

    float nx =  rdot * scale / half_w;   /* -1 (left)  .. +1 (right) */
    float ny = -udot * scale / half_h;   /* -1 (top)   .. +1 (bottom)
                                            Note: screen Y down, world Y up */

    /* Clip to viewport with a small margin so text doesn't clip at edge. */
    const float CLIP = 0.95f;
    if (nx < -CLIP || nx > CLIP || ny < -CLIP || ny > CLIP) return false;

    *out_x = (int)((0.5f + nx * 0.5f) * (float)hud_w);
    *out_y = (int)((0.5f + ny * 0.5f) * (float)hud_h);
    return true;
}

/* Quake-Live-style segmented ring: `segments` dots evenly spaced
 * around (cx,cy) at radius r.  `progress` in [0,1] picks how many
 * are drawn (from 12 o'clock, clockwise).  When progress hits 0 the
 * ring vanishes, matching the countdown reaching the respawn. */
static void dit_draw_ring_segments(int cx, int cy, int r, int segments,
                                   float progress, uint32_t rgba)
{
    if (progress <= 0.0f || segments <= 0) return;
    if (progress > 1.0f) progress = 1.0f;
    int drawn = (int)(progress * segments + 0.5f);
    if (drawn < 1) drawn = 1;
    if (drawn > segments) drawn = segments;
    const float two_pi = 6.2831853f;
    const float half_pi = 1.5707963f;
    for (int i = 0; i < drawn; i++) {
        float ang = -half_pi + (two_pi * i) / segments;
        int px = cx + (int)(r * cosf(ang) + 0.5f) - 1;
        int py = cy + (int)(r * sinf(ang) + 0.5f) - 1;
        R_DrawFill32(px, py, 2, 2, rgba);
    }
}

void DIT_DrawScreenLabels(int hud_w, int hud_h, int font_pic)
{
    int mode = cl_demo_item_timers_world
             ? cl_demo_item_timers_world->integer : 0;
    /* Projected 3D countdown labels live in the world layer — mode 1 or 3. */
    if (mode != 1 && mode != 3) return;
    /* Demo-playback only — canonical predicate covers .dm2 and .mvd2. */
    if (!Q2PROX_DemoVisualActive()) return;
    if (!s.filled || (s.item_count == 0 && s.synth_count == 0)) return;
    if (cls.state != ca_active) return;

    /* Ghost-model alpha drives the label + ring opacity so the
     * whole item-timer visual fades together. */
    float ghost_a = cl_demo_item_timers_world_alpha
                  ? cl_demo_item_timers_world_alpha->value : 0.4f;
    if (ghost_a <= 0.0f) return;
    if (ghost_a > 1.0f)  ghost_a = 1.0f;
    /* Floor so text stays legible at very low ghost alpha. */
    float vis_a = ghost_a < 0.35f ? 0.35f : ghost_a;
    uint8_t vis_a8 = (uint8_t)(vis_a * 255.0f + 0.5f);

    int now_ms = DIT_GetDisplayServertime();

    dit_item_info_t infos[DIT_MAX_ITEMS];
    int count = 0;
    DIT_GetItemInfos(now_ms, infos, DIT_MAX_ITEMS, &count);

    for (int i = 0; i < count; i++) {
        dit_item_info_t *inf = &infos[i];

        /* Ready items: no label — the real model is already on screen. */
        if (inf->is_ready) continue;

        /* Respect per-subtype category toggles. */
        if (!dit_subtype_enabled((dit_subtype_t)inf->subtype))
            continue;

        /* Project anchor + slight height offset so text floats above ghost. */
        vec3_t label_pos;
        VectorCopy(inf->anchor, label_pos);
        label_pos[2] += 48.0f;

        int sx, sy;
        if (!dit_world_to_hud(label_pos, hud_w, hud_h, &sx, &sy))
            continue;

        /* Build label text — countdown or `?` for waiting items. */
        char buf[24];
        bool  draw_ring = false;
        float ring_progress = 0.0f;
        if (inf->countdown_known && inf->countdown_ms > 0) {
            int secs = (inf->countdown_ms + 999) / 1000;
            Q_snprintf(buf, sizeof(buf), "%ds", secs);
            /* Progress = remaining / 30 s window.  A more precise
             * value would use the item's observed respawn interval
             * but 30 s is a reasonable visual baseline — depletes
             * smoothly to zero as countdown ticks to 0. */
            float p = inf->countdown_ms / 30000.0f;
            if (p > 1.0f) p = 1.0f;
            ring_progress = p;
            draw_ring = true;
        } else {
            Q_strlcpy(buf, "?", sizeof(buf));
        }

        /* Background pill — dark translucent. Use canonical
         * MakeColor() packing; the prior `(0u) | (alpha & 0xff)`
         * shape stuffed alpha into the LOW byte instead of the
         * canonical HIGH byte, leaving the pill transparent
         * or wrong-tinted on most platforms. */
        int tw = (int)strlen(buf) * 8 + 4;
        int th = 10;
        uint32_t pill_rgba = MakeColor(0, 0, 0,
                                       (byte)(vis_a8 * 160 / 255));
        R_DrawFill32(sx - tw / 2, sy - th / 2, tw, th, pill_rgba);
        AH_PickBox(AH_DEMO_TIMERS,(vrect_t){sx-tw/2,sy-th/2,tw,th},hud_w,hud_h);

        /* Text/ring colour — adaptive mode overrides; otherwise per-item
         * manual cvar, falling back to the kind-tinted legacy colour. */
        uint32_t legacy = dit_kind_color(inf->kind, vis_a8);
        uint32_t text_col = legacy, ring_col = legacy;
        DIT_GetSubtypeDrawColors(inf->subtype, vis_a8, legacy, legacy,
                                 &text_col, &ring_col);

        R_SetColor(text_col);
        /* Q2PRO-X 2026-04-26 Phase 3 (partial): countdown text is
         * locally formatted ASCII ("Ns" pattern).  Route through
         * Iskra when cl_hud_font_mode=1, else legacy. */
        if (IFaceFont_HudEnabled()) {
            IFaceFont_DrawHudString(sx - tw / 2 + 2, sy - th / 2 + 1, 0,
                                 strlen(buf), buf, font_pic);
        } else {
            R_DrawString(sx - tw / 2 + 2, sy - th / 2 + 1, 0,
                         sizeof(buf), buf, font_pic);
        }
        R_SetColor(~0u);

        /* Segmented ring around the pill.  Radius chosen so the
         * ring circles the "Ns" text without overlap. */
        if (draw_ring) {
            int ring_r = (tw > th ? tw : th) / 2 + 4;
            dit_draw_ring_segments(sx, sy, ring_r, 16, ring_progress,
                                   ring_col);
        }
    }
}
