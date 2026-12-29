// vis_items.c — client-side item visibility highlighting

#include "client/esports.h"
#include "vis_items.h"
#include "player_appearance.h"
#include "common/files.h"
#include "vis_items_plan.h"

/* Player highlight mode taxonomy. Raw integer values are the numeric
 * encoding stored in `cl_vis_players_mode` — DO NOT RENUMBER. Old
 * configs must keep their meaning. Append only. */
typedef enum {
    VIS_PLAYER_MODE_OFF   = 0,
    VIS_PLAYER_MODE_ALL   = 1,
    VIS_PLAYER_MODE_FFA   = 2,   // stable slot palette
    VIS_PLAYER_MODE_DUEL  = 3,
    VIS_PLAYER_MODE_AUTO  = 4,   // prefers team, then duel, then fallback
    VIS_PLAYER_MODE_TEAM  = 5,
    VIS_PLAYER_MODE_MODEL = 6,   // per-player-model color
    VIS_PLAYER_MODE_MODEL_PARTS = 7, // per-player-model/body-part color
} vis_player_mode_t;

#define VIS_PLAYER_MODE_FIRST   VIS_PLAYER_MODE_OFF
#define VIS_PLAYER_MODE_LAST    VIS_PLAYER_MODE_MODEL_PARTS

/* Dynamic per-model cvar prefix. Full cvar name is
 * `cl_vis_player_model_color_<sanitized>` where `<sanitized>` is
 * the model directory name passed through `vi_sanitize_model_name`
 * (lower-case a-z 0-9 _; other bytes → '_'; path separators rejected;
 * bounded length). See `VI_PlayerModelColorCvarName`. */
#define VIS_PLAYER_MODEL_COLOR_PREFIX  "cl_vis_player_model_color_"

typedef enum {
    VIS_PLAYER_PART_HEAD = 0,
    VIS_PLAYER_PART_ARMS,
    VIS_PLAYER_PART_TORSO,
    VIS_PLAYER_PART_LEGS,
    VIS_PLAYER_PART_WEAPON,
    VIS_PLAYER_PART_COUNT
} vis_player_part_t;

typedef enum {
    VIS_PLAYER_PART_MODEL_MALE = 0,
    VIS_PLAYER_PART_MODEL_FEMALE,
    VIS_PLAYER_PART_MODEL_CYBORG,
    VIS_PLAYER_PART_MODEL_COUNT
} vis_player_part_model_t;

static const char *const s_vis_player_part_names[VIS_PLAYER_PART_COUNT] = {
    "head", "arms", "torso", "legs", "weapon"
};

static const char *const s_vis_player_part_model_names[VIS_PLAYER_PART_MODEL_COUNT] = {
    "male", "female", "cyborg"
};

// Forward declarations for the player-model color console commands,
// registered in VI_Init but defined near VI_ItemsInfo_f below.
static void VI_PlayerModelColor_f(void);
static void VI_PlayerModelsInfo_f(void);
static void VI_PlayerModelColorsReset_f(void);

/* Q2PRO-X 2026-04-26: lightweight perf counters so PO can isolate
 * the highlight-FPS regression without a profiler.  Updated in
 * VI_AddHighlightEntity and VI_AddPlayerHighlight; printed via the
 * `vis_perf` console command (current-frame snapshot + cumulative
 * since last reset).  Zero overhead when disabled — counters live
 * in static storage and the increments are simple int adds. */
typedef struct {
    int items_classified;     /* VI_ShouldHighlight returned true */
    int item_shell_drawn;     /* RF_TRANSLUCENT|RF_VIS_SHELL added */
    int item_tint_drawn;      /* RF_TRANSLUCENT|RF_VIS_TINT added */
    int item_emit_drawn;      /* RF_VIS_ADDITIVE additive emit added — LEGACY two-entity path */
    int item_emit_combined_entities; /* RF_VIS_EMIT_COMBINED entities submitted (one per item, replaces the legacy pair) */
    int player_drawn;         /* VI_AddPlayerHighlight ran (any pass) */
} vi_perf_counters_t;

static vi_perf_counters_t s_vi_perf_cur;     /* current frame */
static vi_perf_counters_t s_vi_perf_last;    /* last completed frame */
static unsigned          s_vi_perf_frames;   /* frames since reset */
static vi_perf_counters_t s_vi_perf_acc;     /* accumulated since reset */
static void VI_PerfDump_f(void);
static void VI_PerfReset_f(void);

/* Forward decls so VI_GetPlayerSlotColor (defined near the top of the
 * file alongside VI_GetItemClassColor) can call team / duel resolvers
 * which are defined further down. */
static bool VI_GetTeamColor(int entnum, color_t *out);
static bool VI_GetDuelColor(int entnum, color_t *out);

// Master controls.
static cvar_t *cl_vis_enable;
static cvar_t *cl_vis_singleplayer;
static cvar_t *cl_vis_items;
static cvar_t *cl_vis_weapons;  // master weapon gate
static cvar_t *cl_vis_items_style;
static cvar_t *cl_vis_items_alpha;
static cvar_t *cl_vis_items_shell_alpha;
static cvar_t *cl_vis_items_shell_scale;
static cvar_t *cl_vis_items_brightness;
static cvar_t *cl_vis_items_scale;
static cvar_t *cl_vis_weapons_scale;
static cvar_t *cl_vis_highlight_fixture;

// Player highlighting.
static cvar_t *cl_vis_players;
static cvar_t *cl_vis_players_self;
static cvar_t *cl_vis_players_mode;
static cvar_t *cl_vis_players_style;
static cvar_t *cl_vis_players_alpha;
static cvar_t *cl_vis_players_shell_alpha;
static cvar_t *cl_vis_players_shell_scale;
static cvar_t *cl_vis_players_scale;         // Q2PRO-X: player model scale boost — SP/demo only
static cvar_t *cl_vis_players_brightness;
static cvar_t *cl_vis_players_color;

/* TZ 2026-06-01 — player model PART tinting (head/arms/torso/legs/weapon).
 * User-facing cvars are CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL, matching the
 * cl_vis_players_* system (shows `(M)` scope badge).  Debug visualization is
 * intentionally non-archived so a temporary probe cannot leak into release
 * configs.  Feature master defaults OFF so the existing whole-player tint /
 * highlight behaviour is unchanged until the user opts in.  Per-model dynamic
 * overrides (Phase E) are created lazily elsewhere, not declared here. */
static cvar_t *cl_vis_player_parts;            // master 0/1
static cvar_t *cl_vis_player_parts_head;       // per-part enables
static cvar_t *cl_vis_player_parts_arms;
static cvar_t *cl_vis_player_parts_torso;
static cvar_t *cl_vis_player_parts_legs;
static cvar_t *cl_vis_player_parts_weapon;
static cvar_t *cl_vis_player_parts_source;     // 0 manual / 1 derived / 2 identity-head / 3 per-model
static cvar_t *cl_vis_player_parts_identity;   // 0 slot / 1 name / 2 model / 3 off
static cvar_t *cl_vis_player_parts_head_color; // manual colours
static cvar_t *cl_vis_player_parts_arms_color;
static cvar_t *cl_vis_player_parts_torso_color;
static cvar_t *cl_vis_player_parts_legs_color;
static cvar_t *cl_vis_player_parts_weapon_color;
static cvar_t *cl_vis_player_parts_weapon_source; // 0 existing weapon palette / 1 custom part colour
static cvar_t *cl_vis_player_parts_alpha;      // visual strength
static cvar_t *cl_vis_player_parts_brightness;
static cvar_t *cl_vis_player_parts_fullbright;
static cvar_t *cl_vis_player_parts_replace_tint; // 1 replace whole-player tint / 0 stack
static cvar_t *cl_vis_player_parts_no_shell;     // suppress legacy outline in Model+parts
static cvar_t *cl_vis_player_parts_mask_mode;  // 0 procedural / 1 mask-or-proc / 2 mask-only
static cvar_t *cl_vis_player_parts_legs_end;   // procedural thresholds
static cvar_t *cl_vis_player_parts_head_start;
static cvar_t *cl_vis_player_parts_softness;
static cvar_t *cl_vis_player_parts_arms_z_min;
static cvar_t *cl_vis_player_parts_arms_z_max;
static cvar_t *cl_vis_player_parts_arms_side;
static cvar_t *cl_vis_player_parts_arms_softness;
static cvar_t *cl_vis_player_parts_head_value; // derived-source per-part value shifts
static cvar_t *cl_vis_player_parts_arms_value;
static cvar_t *cl_vis_player_parts_torso_value;
static cvar_t *cl_vis_player_parts_legs_value;
static cvar_t *cl_vis_player_parts_weapon_value;
static cvar_t *cl_vis_player_parts_view_weapon; // optional first-person weapon tint
static cvar_t *cl_vis_player_parts_debug;
static cvar_t *cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_COUNT][VIS_PLAYER_PART_COUNT];
static cvar_t *cl_vis_players_duel_primary_color;
static cvar_t *cl_vis_players_duel_secondary_color;
static cvar_t *cl_vis_players_auto_fallback;
static cvar_t *cl_vis_players_duel_hold_ms;
static cvar_t *cl_vis_players_team_friendly_color;
static cvar_t *cl_vis_players_team_enemy_color;
static cvar_t *cl_vis_players_team_fallback;
static cvar_t *cl_vis_players_team_hold_ms;
static cvar_t *cl_vis_players_team_source;

// Team source state.
#define VIS_TEAM_UNKNOWN  0
#define VIS_TEAM_FRIENDLY 1
#define VIS_TEAM_ENEMY    2

typedef struct {
    int     player_team[MAX_CLIENTS];   // VIS_TEAM_* per slot
    int     local_team_id;              // team identifier for local player (-1 = unknown)
    bool    strong;                     // true if adapter has confident team data
    unsigned stable_since;              // when current mapping became stable
    bool    committed;                  // held long enough
} team_state_t;

static team_state_t s_team;

// Duel candidate tracker.
#define MAX_DUEL_CANDIDATES 2

typedef struct {
    int         slots[MAX_DUEL_CANDIDATES]; // client slots (-1 = empty)
    int         count;
    unsigned    stable_since;   // cls.realtime when current set became stable
    bool        committed;      // true when held long enough
} duel_tracker_t;

static duel_tracker_t s_duel;

// Recent-seen player roster: tracks last_seen_time per client slot.
#define ROSTER_WINDOW_MS 3000
static unsigned s_roster_last_seen[MAX_CLIENTS];

// Per-class enable cvars.
static cvar_t *cl_vis_class_enable[VI_COUNT];

// Per-class color cvars.
static cvar_t *cl_vis_class_color[VI_COUNT];

// Cached modelindex → item class mapping.
#define MAX_VIS_MODELS 8192
static vis_item_class_t s_model_class[MAX_VIS_MODELS];
static int s_class_count[VI_COUNT];

// Parsed color cache.
static color_t s_class_rgba[VI_COUNT];
static bool s_colors_dirty = true;

/* 2026-04-26 perf: cache the `deathmatch` cvar pointer.  Both
 * VI_AddHighlightEntity and VI_GetItemScale used to call
 * Cvar_VariableInteger("deathmatch") inside their hot loop, which
 * walks the cvar hash table by string PER ENTITY PER FRAME.  On a
 * live deathmatch server with 30-50 highlightable items that's
 * 60-100 string hash lookups per frame — the user reported a 800-
 * 500 fps drop with highlighting on (vs ~1000 off).  We resolve the
 * cvar pointer lazily on first use and read its `integer` field
 * directly thereafter.  Lazy because `deathmatch` is registered by
 * the game DLL, not the client — it doesn't exist at VI_Init time. */
static cvar_t *s_dm_cvar;
static bool    s_dm_cvar_tried;

static int vi_deathmatch_integer(void)
{
    if (!s_dm_cvar_tried) {
        s_dm_cvar_tried = true;
        s_dm_cvar       = Cvar_FindVar("deathmatch");
    }
    return s_dm_cvar ? s_dm_cvar->integer : 0;
}

/* Reset the deathmatch-cvar cache on map change so a server that
 * registers the cvar after the previous map (rare but possible) is
 * picked up.  Cheap (one zero + one bool reset). */
static void vi_invalidate_dm_cache(void)
{
    s_dm_cvar       = NULL;
    s_dm_cvar_tried = false;
}

// =========================================================================
// Color parsing: accepts "R G B" (0-255) or "#RRGGBB"
// =========================================================================

static bool VI_ParseColor(const char *str, color_t *out)
{
    if (!str || !str[0]) return false;

    if (str[0] == '#' && strlen(str) == 7) {
        unsigned r, g, b;
        if (sscanf(str + 1, "%2x%2x%2x", &r, &g, &b) == 3) {
            out->u8[0] = r;
            out->u8[1] = g;
            out->u8[2] = b;
            out->u8[3] = 255;
            return true;
        }
    }

    int r, g, b;
    if (sscanf(str, "%d %d %d", &r, &g, &b) == 3) {
        out->u8[0] = Q_clip(r, 0, 255);
        out->u8[1] = Q_clip(g, 0, 255);
        out->u8[2] = Q_clip(b, 0, 255);
        out->u8[3] = 255;
        return true;
    }

    return false;
}

static void vi_color_changed(cvar_t *self)
{
    s_colors_dirty = true;
}

/* ==========================================================================
 * Fallback-cvar clamp callbacks.
 *
 * The pairs menu rows for `cl_vis_players_auto_fallback`,
 * `cl_vis_players_team_fallback`, and `cl_vis_players_team_source` match
 * their stored values against a set of numeric labels. A stale config —
 * e.g. one written by a previous `values` menu row that used zero-based
 * indices — can contain out-of-range numbers (0 for fallbacks whose valid
 * domain starts at 1, or a negative/huge number). The runtime render path
 * already clamps these on READ, so behavior is unaffected, but the menu
 * renders "???" when no item matches exactly.
 *
 * These callbacks heal the stored string whenever the cvar changes (load,
 * set, demo_visual apply). Writing back via FROM_CODE does NOT dirty any
 * scope, so no persistence ping-pong. The callback is re-entrant-safe
 * because after the clamp, the new value is in-range and the next
 * invocation is a no-op.
 * ========================================================================== */

static void vi_auto_fallback_changed(cvar_t *self)
{
    // Valid domain: 1=all, 2=random FFA.
    if (self->integer < 1 || self->integer > 2)
        Cvar_SetByVar(self, "2", FROM_CODE);
}

static void vi_team_fallback_changed(cvar_t *self)
{
    // Valid domain: 1=all, 2=random FFA, 3=duel.
    if (self->integer < 1 || self->integer > 3)
        Cvar_SetByVar(self, "3", FROM_CODE);
}

static void vi_team_source_changed(cvar_t *self)
{
    // Valid domain: 0=off, 1=auto, 2=opentdm.
    if (self->integer < 0 || self->integer > 2)
        Cvar_SetByVar(self, "1", FROM_CODE);
}

static void vi_player_parts_source_changed(cvar_t *self)
{
    if (self->integer != 0 && self->integer != 3)
        Cvar_SetByVar(self, "0", FROM_CODE);
}

static void vi_player_part_model_color_changed(cvar_t *self)
{
    if (!self->string[0])
        Cvar_SetByVar(self, "global", FROM_CODE);
}

static bool VI_PlayerPartModeActive(void)
{
    return cl_vis_players_mode
        && cl_vis_players_mode->integer == VIS_PLAYER_MODE_MODEL_PARTS;
}

/* Renderer prewarm: part-tint highlight copies can be drawn (the mode alone,
 * since player appearance colours highlight past the cl_vis_players gate). */
bool VI_PlayerPartTintWanted(void)
{
    return VI_PlayerPartModeActive();
}

static void VI_RefreshColors(void)
{
    for (int i = 1; i < VI_COUNT; i++) {
        color_t c = { .u32 = MakeColor(255, 255, 255, 255) };
        if (cl_vis_class_color[i])
            VI_ParseColor(cl_vis_class_color[i]->string, &c);
        s_class_rgba[i] = c;
    }
    s_colors_dirty = false;
}

// =========================================================================
// Model path → item class classifier
// =========================================================================

typedef struct {
    const char *path;
    vis_item_class_t cls;
} vis_model_entry_t;

static const vis_model_entry_t s_item_models[] = {
    // Health
    { "models/items/healing/stimpack/tris.md2",     VI_HEALTH_SMALL },
    { "models/items/healing/medium/tris.md2",       VI_HEALTH_MEDIUM },
    { "models/items/healing/large/tris.md2",        VI_HEALTH_LARGE },
    { "models/items/mega_h/tris.md2",               VI_HEALTH_MEGA },

    // Armor
    { "models/items/armor/shard/tris.md2",          VI_ARMOR_SHARD },
    { "models/items/armor/jacket/tris.md2",         VI_ARMOR_JACKET },
    { "models/items/armor/combat/tris.md2",         VI_ARMOR_COMBAT },
    { "models/items/armor/body/tris.md2",           VI_ARMOR_BODY },
    { "models/items/armor/screen/tris.md2",         VI_ARMOR_SCREEN },
    { "models/items/armor/shield/tris.md2",         VI_ARMOR_SHIELD },

    // Weapons (per-weapon classes)
    { "models/weapons/g_shotg/tris.md2",            VI_WEAPON_SHOTGUN },
    { "models/weapons/g_shotg2/tris.md2",           VI_WEAPON_SSHOTGUN },
    { "models/weapons/g_machn/tris.md2",            VI_WEAPON_MACHINEGUN },
    { "models/weapons/g_chain/tris.md2",            VI_WEAPON_CHAINGUN },
    { "models/weapons/g_launch/tris.md2",           VI_WEAPON_GRENADE },
    { "models/weapons/g_rocket/tris.md2",           VI_WEAPON_ROCKET },
    { "models/weapons/g_hyperb/tris.md2",           VI_WEAPON_HYPERBLASTER },
    { "models/weapons/g_rail/tris.md2",             VI_WEAPON_RAILGUN },
    { "models/weapons/g_bfg/tris.md2",              VI_WEAPON_BFG },

    // Ammo
    { "models/items/ammo/grenades/medium/tris.md2", VI_AMMO },
    { "models/items/ammo/shells/medium/tris.md2",   VI_AMMO },
    { "models/items/ammo/bullets/medium/tris.md2",  VI_AMMO },
    { "models/items/ammo/cells/medium/tris.md2",    VI_AMMO },
    { "models/items/ammo/rockets/medium/tris.md2",  VI_AMMO },
    { "models/items/ammo/slugs/medium/tris.md2",    VI_AMMO },

    // Powerups
    { "models/items/quaddama/tris.md2",             VI_POWERUP },
    { "models/items/invulner/tris.md2",             VI_POWERUP },
    { "models/items/silencer/tris.md2",             VI_POWERUP },
    { "models/items/breather/tris.md2",             VI_POWERUP },
    { "models/items/enviro/tris.md2",               VI_POWERUP },
    { "models/items/adrenal/tris.md2",              VI_POWERUP },
    { "models/items/band/tris.md2",                 VI_POWERUP },
    { "models/items/pack/tris.md2",                 VI_POWERUP },

    { NULL, VI_NONE }
};

bloom_category_t VI_BloomCategory(vis_item_class_t cls)
{
    if (cls >= VI_HEALTH_SMALL && cls <= VI_HEALTH_MEGA) return BLOOM_HEALTH;
    if (cls >= VI_ARMOR_SHARD && cls <= VI_ARMOR_SHIELD) return BLOOM_ARMOR;
    if (cls >= VI_WEAPON_SHOTGUN && cls <= VI_WEAPON_BFG) return BLOOM_WEAPONS;
    if (cls == VI_AMMO) return BLOOM_AMMO;
    if (cls == VI_POWERUP) return BLOOM_POWERUPS;
    if (cls == VI_KEY) return BLOOM_KEYS;
    return BLOOM_MODELS;
}

static vis_item_class_t VI_ClassifyPath(const char *path)
{
    if (!path || !path[0])
        return VI_NONE;

    for (const vis_model_entry_t *e = s_item_models; e->path; e++) {
        if (!Q_stricmp(path, e->path))
            return e->cls;
    }

    // Fallback: keys by path prefix.
    if (!Q_strncasecmp(path, "models/items/keys/", 18))
        return VI_KEY;

    return VI_NONE;
}

static vis_item_class_t VI_ClassifyWeaponClass(cl_weapon_class_t wc)
{
    switch (wc) {
    case CL_WC_SHOTGUN:          return VI_WEAPON_SHOTGUN;
    case CL_WC_SSHOTGUN:         return VI_WEAPON_SSHOTGUN;
    case CL_WC_MACHINEGUN:       return VI_WEAPON_MACHINEGUN;
    case CL_WC_CHAINGUN:         return VI_WEAPON_CHAINGUN;
    case CL_WC_GRENADES:
    case CL_WC_GRENADE_LAUNCHER: return VI_WEAPON_GRENADE;
    case CL_WC_ROCKET_LAUNCHER:  return VI_WEAPON_ROCKET;
    case CL_WC_HYPERBLASTER:     return VI_WEAPON_HYPERBLASTER;
    case CL_WC_RAILGUN:          return VI_WEAPON_RAILGUN;
    case CL_WC_BFG:              return VI_WEAPON_BFG;
    default:                     return VI_NONE;
    }
}

static vis_item_class_t VI_ClassifyPlayerWeaponIndex(int weapon_index)
{
    if (weapon_index < 0 || weapon_index >= cl.numWeaponModels)
        return VI_NONE;
    return VI_ClassifyWeaponClass(CL_ClassifyWeaponName(cl.weaponModels[weapon_index]));
}

// =========================================================================
// =========================================================================
// Player FFA color palette
// =========================================================================

static const color_t s_ffa_palette[] = {
    { .u8 = {   0, 255, 255, 255 } },  // cyan
    { .u8 = { 102, 255, 102, 255 } },  // lime
    { .u8 = { 255, 255,   0, 255 } },  // yellow
    { .u8 = { 255, 153,  51, 255 } },  // orange
    { .u8 = { 255,   0, 255, 255 } },  // magenta
    { .u8 = {   0,   0, 255, 255 } },  // blue
    { .u8 = { 255,   0,   0, 255 } },  // red
    { .u8 = {  51, 204, 153, 255 } },  // teal
};

#define FFA_PALETTE_SIZE q_countof(s_ffa_palette)

// =========================================================================
// Public API
// =========================================================================

static const char *s_class_names[VI_COUNT] = {
    [VI_NONE]           = "none",
    [VI_HEALTH_SMALL]   = "health_small",
    [VI_HEALTH_MEDIUM]  = "health_medium",
    [VI_HEALTH_LARGE]   = "health_large",
    [VI_HEALTH_MEGA]    = "health_mega",
    [VI_ARMOR_SHARD]    = "armor_shard",
    [VI_ARMOR_JACKET]   = "armor_jacket",
    [VI_ARMOR_COMBAT]   = "armor_combat",
    [VI_ARMOR_BODY]     = "armor_body",
    [VI_ARMOR_SCREEN]       = "armor_screen",
    [VI_ARMOR_SHIELD]       = "armor_shield",
    [VI_WEAPON_SHOTGUN]     = "weapon_shotgun",
    [VI_WEAPON_SSHOTGUN]    = "weapon_sshotgun",
    [VI_WEAPON_MACHINEGUN]  = "weapon_machinegun",
    [VI_WEAPON_CHAINGUN]    = "weapon_chaingun",
    [VI_WEAPON_GRENADE]     = "weapon_grenade",
    [VI_WEAPON_ROCKET]      = "weapon_rocket",
    [VI_WEAPON_HYPERBLASTER]= "weapon_hyperblaster",
    [VI_WEAPON_RAILGUN]     = "weapon_railgun",
    [VI_WEAPON_BFG]         = "weapon_bfg",
    [VI_AMMO]               = "ammo",
    [VI_POWERUP]        = "powerup",
    [VI_KEY]            = "key",
};

static const struct {
    const char *cvar_enable;
    const char *cvar_color;
    const char *default_color;
} s_class_defs[VI_COUNT] = {
    [VI_NONE]           = { NULL, NULL, NULL },
    [VI_HEALTH_SMALL]   = { "cl_vis_health_small",   "cl_vis_health_small_color",   "#00ff00" },
    [VI_HEALTH_MEDIUM]  = { "cl_vis_health_medium",  "cl_vis_health_medium_color",  "#00ff00" },
    [VI_HEALTH_LARGE]   = { "cl_vis_health_large",   "cl_vis_health_large_color",   "#00ff00" },
    [VI_HEALTH_MEGA]    = { "cl_vis_health_mega",    "cl_vis_health_mega_color",    "#ff00ff" },
    [VI_ARMOR_SHARD]    = { "cl_vis_armor_shard",    "cl_vis_armor_shard_color",    "#00ffff" },
    [VI_ARMOR_JACKET]   = { "cl_vis_armor_jacket",   "cl_vis_armor_jacket_color",   "#00ff00" },
    [VI_ARMOR_COMBAT]   = { "cl_vis_armor_combat",   "cl_vis_armor_combat_color",   "#ffff00" },
    [VI_ARMOR_BODY]     = { "cl_vis_armor_body",     "cl_vis_armor_body_color",     "#ff0000" },
    [VI_ARMOR_SCREEN]       = { "cl_vis_armor_screen",          "cl_vis_armor_screen_color",          "#00ffff" },
    [VI_ARMOR_SHIELD]       = { "cl_vis_armor_shield",          "cl_vis_armor_shield_color",          "#0000ff" },
    [VI_WEAPON_SHOTGUN]     = { "cl_vis_weapon_shotgun",        "cl_vis_weapon_shotgun_color",        "#999999" },
    [VI_WEAPON_SSHOTGUN]    = { "cl_vis_weapon_sshotgun",       "cl_vis_weapon_sshotgun_color",       "#999999" },
    [VI_WEAPON_MACHINEGUN]  = { "cl_vis_weapon_machinegun",     "cl_vis_weapon_machinegun_color",     "#cc9933" },
    [VI_WEAPON_CHAINGUN]    = { "cl_vis_weapon_chaingun",       "cl_vis_weapon_chaingun_color",       "#cc9933" },
    [VI_WEAPON_GRENADE]     = { "cl_vis_weapon_grenade",        "cl_vis_weapon_grenade_color",        "#993333" },
    [VI_WEAPON_ROCKET]      = { "cl_vis_weapon_rocket",         "cl_vis_weapon_rocket_color",         "#ff0000" },
    [VI_WEAPON_HYPERBLASTER]= { "cl_vis_weapon_hyperblaster",   "cl_vis_weapon_hyperblaster_color",   "#99cc33" },
    [VI_WEAPON_RAILGUN]     = { "cl_vis_weapon_railgun",        "cl_vis_weapon_railgun_color",        "#0000ff" },
    [VI_WEAPON_BFG]         = { "cl_vis_weapon_bfg",            "cl_vis_weapon_bfg_color",            "#33cc99" },
    [VI_AMMO]               = { "cl_vis_ammo",                  "cl_vis_ammo_color",                  "#ffffff" },
    [VI_POWERUP]        = { "cl_vis_powerups",       "cl_vis_powerups_color",       "#0000ff" },
    [VI_KEY]            = { "cl_vis_keys",           "cl_vis_keys_color",           "#ff00ff" },
};

static cvar_t *symbols, *symbol_range, *symbol_size, *symbol_group[5];
static cvar_t *symbol_scale[q_countof(symbol_group)];
static cvar_t *symbol_alpha, *symbol_smooth;
static struct { qhandle_t image; float proportion; bool loaded; } symbol_cache[MAX_VIS_MODELS];
static struct { int modelindex; bool far; } symbol_state[MAX_EDICTS];

static const char *symbol_name(vis_item_class_t cls, int index)
{
    static const char *const common[VI_COUNT] = {
        [VI_HEALTH_SMALL]="i_smallhealth", [VI_HEALTH_MEDIUM]="i_mediumhealth",
        [VI_HEALTH_LARGE]="i_largehealth", [VI_HEALTH_MEGA]="i_megahealth",
        [VI_ARMOR_SHARD]="i_armorshard", [VI_ARMOR_JACKET]="i_jacketarmor",
        [VI_ARMOR_COMBAT]="i_combatarmor", [VI_ARMOR_BODY]="i_bodyarmor",
        [VI_ARMOR_SCREEN]="i_powerscreen", [VI_ARMOR_SHIELD]="i_powershield",
    };
    static const struct { const char *part, *pic; } extra[] = {
        {"/shells/","a_shells"}, {"/grenades/","a_grenades"}, {"/bullets/","a_bullets"},
        {"/cells/","a_cells"}, {"/slugs/","a_slugs"}, {"/rockets/","a_rockets"},
        {"/quaddama/","p_quad"}, {"/invulner/","p_invulnerability"}, {"/silencer/","p_silencer"},
        {"/breather/","p_rebreather"}, {"/enviro/","p_envirosuit"}, {"/adrenal/","p_adrenaline"},
        {"/band/","p_bandolier"}, {"/pack/","i_pack"}
    };
    if (common[cls]) return common[cls];
    const char *path=cl.configstrings[cl.csr.models+index];
    if (path)
        for (size_t i=0;i<q_countof(extra);i++)
            if (strstr(path,extra[i].part)) return extra[i].pic;
    return NULL;
}

typedef struct {
    int style;
    color_t base, color;
    float brightness, emit, scale, shell, tint;
} vi_item_style_t;

static vi_item_style_t VI_ItemStyle(vis_item_class_t cls)
{
    if (s_colors_dirty)
        VI_RefreshColors();

    int style = cl_vis_items_style ? cl_vis_items_style->integer : VIS_STYLE_SHELL_TINT;
    color_t color = s_class_rgba[cls];

    // Two-pass brightness model:
    // - base_gain = min(brightness, 1.0): dims the base overlay color for brightness < 1
    // - emit_gain = max(brightness - 1.0, 0.0): additive emissive glow for brightness > 1
    float brightness = cl_vis_items_brightness ? Q_clipf(cl_vis_items_brightness->value, 0.0f, 10.0f) : 1.0f;
    float base_gain = Q_clipf(brightness, 0.0f, 1.0f);
    float emit_gain = Q_clipf(brightness - 1.0f, 0.0f, 9.0f);
    float emit_alpha = Q_clipf(emit_gain / 4.0f, 0.0f, 1.0f);

    // Compute dimmed base color (for brightness < 1.0).
    color_t base_color = color;
    if (base_gain < 1.0f) {
        base_color.u8[0] = (byte)(color.u8[0] * base_gain);
        base_color.u8[1] = (byte)(color.u8[1] * base_gain);
        base_color.u8[2] = (byte)(color.u8[2] * base_gain);
    }

    float sscale = cl_vis_items_shell_scale ? Q_clipf(cl_vis_items_shell_scale->value, 0.01f, 4.0f) : 1.0f;
    // Match the existing live multiplayer thickness caps for both representations.
    if (cl.maxclients > 1 && !Q2PROX_DemoVisualActive()) {
        if (vi_deathmatch_integer() >= 1)
            sscale = Q_clipf(sscale, 0.01f, 0.1f);
        else if (sscale > 1.0f)
            sscale = 1.0f;
    }

    float shell_alpha = cl_vis_items_shell_alpha
                        ? Q_clipf(cl_vis_items_shell_alpha->value, 0.05f, 0.95f)
                        : 0.30f;
    float tint_alpha  = cl_vis_items_alpha
                        ? Q_clipf(cl_vis_items_alpha->value, 0.05f, 0.95f)
                        : 0.25f;

    return (vi_item_style_t){ style, base_color, color, brightness, emit_alpha, sscale, shell_alpha, tint_alpha };
}

static void VI_StyleSymbol(entity_t *ent, vis_item_class_t cls)
{
    // Reuse the entity's overlay payload without setting 3D mesh render flags.
    ent->vis_shell_alpha = ent->vis_tint_alpha = 0;
    ent->vis_emit_shell_alpha = ent->vis_emit_tint_alpha = 0;
    if (!VI_IsEnabled() || !VI_ShouldHighlight(cls))
        return;
    const vi_item_style_t s = VI_ItemStyle(cls);
    if (s.brightness <= 0)
        return;
    ent->vis_tint_rgba = s.base;
    ent->vis_emit_rgba = s.color;
    if (s.style == VIS_STYLE_SHELL || s.style == VIS_STYLE_SHELL_TINT) {
        ent->vis_shell_alpha = s.shell;
        ent->vis_shell_scale = s.scale;
        ent->vis_emit_shell_alpha = s.emit;
    }
    if (s.style == VIS_STYLE_TINT || s.style == VIS_STYLE_SHELL_TINT) {
        ent->vis_tint_alpha = s.tint;
        ent->vis_emit_tint_alpha = s.emit * 0.35f;
    }
}

// Compare the longest side of the rest pose, never the rotating screen
// projection. Reference spans keep a typical pickup near its former size
// after removing transparent margins (health, armor, weapon, ammo, power).
static float VI_SymbolProportion(qhandle_t model, vis_item_class_t cls, int group)
{
    static const float reference[] = { 24, 44, 60, 22, 42 };
    vec3_t mins, maxs;
    float ratio = 1;

    if (R_GetModelBounds(model, mins, maxs)) {
        float span = max(maxs[0] - mins[0], maxs[1] - mins[1]);
        span = max(span, maxs[2] - mins[2]);
        if (span > 0 && isfinite(span))
            ratio = Q_clipf(span / reference[group], 0.25f, 1.5f);
    }

    // Keep shards distinct even if a replacement pack uses oversized
    // bounds or the same mesh for a shard and a full armor pickup.
    if (cls == VI_ARMOR_SHARD)
        return min(ratio, 0.36f);
    if (cls >= VI_ARMOR_JACKET && cls <= VI_ARMOR_BODY)
        return max(ratio, 0.65f);
    return ratio;
}

bool VI_ApplySymbol(entity_t *ent,int number,int index,vis_item_class_t cls)
{
    if (!symbols || !symbols->integer || cls<=VI_NONE || cls>=VI_COUNT ||
        index<2 || index>=MAX_VIS_MODELS || index>=cl.csr.max_models ||
        number<=0 || number>=MAX_EDICTS) return false;
    int group=cls<=VI_HEALTH_MEGA ? 0 : cls<=VI_ARMOR_SHIELD ? 1 :
              cls<=VI_WEAPON_BFG ? 2 : cls==VI_AMMO ? 3 : 4;
    int mode=symbol_group[group]->integer;
    if (!mode) mode=symbols->integer;
    if (mode<1 || mode>2) return false;
    if (mode==2) {
        float threshold=Q_clipf(symbol_range->value,64,2048);
        if (symbol_state[number].modelindex==index && symbol_state[number].far)
            threshold*=0.86f;
        symbol_state[number].modelindex=index;
        symbol_state[number].far=DistanceSquared(cl.refdef.vieworg,ent->origin)>=threshold*threshold;
        if (!symbol_state[number].far) return false;
    }
    if (!symbol_cache[index].loaded) {
        const char *pic=symbol_name(cls,index);
        if (cls>=VI_WEAPON_SHOTGUN && cls<=VI_WEAPON_BFG) {
            // Missing or unsupported mesh: retain the ordinary pickup.
            symbol_cache[index].image=R_RegisterPickupIcon(ent->model);
        } else if (pic) {
            char path[MAX_QPATH];
            Q_snprintf(path,sizeof(path),"pics/%s.pcx",pic);
            symbol_cache[index].image=R_RegisterImage(path,IT_SPRITE,IF_OPTIONAL);
            if (!symbol_cache[index].image && cls==VI_HEALTH_MEGA)
                symbol_cache[index].image=R_RegisterImage("pics/p_megahealth.pcx",IT_SPRITE,IF_OPTIONAL);
        }
        symbol_cache[index].proportion = VI_SymbolProportion(ent->model, cls, group);
        symbol_cache[index].loaded=true;
    }
    if (!symbol_cache[index].image) return false;
    VI_StyleSymbol(ent, cls);
    ent->item_symbol=symbol_cache[index].image;
    ent->item_symbol_size = Q_clipf(symbol_size->value, 8, 48)
                          * Q_clipf(symbol_scale[group]->value, 0.25f, 3.0f)
                          * symbol_cache[index].proportion;
    ent->item_symbol_alpha = Q_clipf(symbol_alpha->value, 0, 1);
    ent->item_symbol_smooth = symbol_smooth->integer != 0;
    return true;
}

void VI_Init(void)
{
    const int symbol_flags=CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL;
    symbols=Cvar_Get("cl_item_symbols", "0", symbol_flags);
    symbol_range=Cvar_Get("cl_item_symbol_distance","384",symbol_flags);
    symbol_size=Cvar_Get("cl_item_symbol_size","24",symbol_flags);
    symbol_alpha = Cvar_Get("cl_item_symbol_alpha", "1", symbol_flags);
    symbol_smooth = Cvar_Get("cl_item_symbol_smooth", "1", symbol_flags);
    symbol_group[0]=Cvar_Get("cl_item_symbol_health","0",symbol_flags);
    symbol_group[1]=Cvar_Get("cl_item_symbol_armor","0",symbol_flags);
    symbol_group[2]=Cvar_Get("cl_item_symbol_weapon","0",symbol_flags);
    symbol_group[3]=Cvar_Get("cl_item_symbol_ammo","0",symbol_flags);
    symbol_group[4]=Cvar_Get("cl_item_symbol_power","0",symbol_flags);
    symbol_scale[0] = Cvar_Get("cl_item_symbol_health_scale", "1", symbol_flags);
    symbol_scale[1] = Cvar_Get("cl_item_symbol_armor_scale", "1", symbol_flags);
    symbol_scale[2] = Cvar_Get("cl_item_symbol_weapon_scale", "1", symbol_flags);
    symbol_scale[3] = Cvar_Get("cl_item_symbol_ammo_scale", "1", symbol_flags);
    symbol_scale[4] = Cvar_Get("cl_item_symbol_power_scale", "1", symbol_flags);
    cl_vis_enable       = Cvar_Get("cl_vis_enable",       "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_singleplayer = Cvar_Get("cl_vis_singleplayer", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items        = Cvar_Get("cl_vis_items",        "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_weapons      = Cvar_Get("cl_vis_weapons",      "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items_style  = Cvar_Get("cl_vis_items_style",  "3", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);  // shell_tint
    cl_vis_items_alpha  = Cvar_Get("cl_vis_items_alpha",  "0.25", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items_shell_alpha = Cvar_Get("cl_vis_items_shell_alpha", "0.30", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items_shell_scale = Cvar_Get("cl_vis_items_shell_scale", "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items_brightness  = Cvar_Get("cl_vis_items_brightness",  "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_items_scale       = Cvar_Get("cl_vis_items_scale",       "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_weapons_scale     = Cvar_Get("cl_vis_weapons_scale",     "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_highlight_fixture = Cvar_Get("cl_vis_highlight_fixture", "0", CVAR_SESSION_ONLY);

    // Player highlighting.
    cl_vis_players            = Cvar_Get("cl_vis_players",            "0",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_self       = Cvar_Get("cl_vis_players_self",       "0",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_mode       = Cvar_Get("cl_vis_players_mode",       "1",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_style      = Cvar_Get("cl_vis_players_style",      "3",      CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_alpha      = Cvar_Get("cl_vis_players_alpha",      "0.20",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_shell_alpha= Cvar_Get("cl_vis_players_shell_alpha","0.28",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_shell_scale= Cvar_Get("cl_vis_players_shell_scale","0.02",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    /* Q2PRO-X player model scale boost — applied ONLY in single-player
     * or during demo playback (.dm2 / .mvd2). On a live deathmatch
     * server the value is ignored and the stock player size is used,
     * so this cvar can never become a competitive visibility advantage.
     * See VI_GetPlayerScale() for the gate. */
    cl_vis_players_scale      = Cvar_Get("cl_vis_players_scale",      "1.0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_brightness = Cvar_Get("cl_vis_players_brightness", "1.0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_color      = Cvar_Get("cl_vis_players_color",      "#00ffff",CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_duel_primary_color   = Cvar_Get("cl_vis_players_duel_primary_color",   "#ffff00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_duel_secondary_color = Cvar_Get("cl_vis_players_duel_secondary_color", "#00ffff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_auto_fallback = Cvar_Get("cl_vis_players_auto_fallback", "2", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_auto_fallback->changed = vi_auto_fallback_changed;
    vi_auto_fallback_changed(cl_vis_players_auto_fallback);
    cl_vis_players_duel_hold_ms  = Cvar_Get("cl_vis_players_duel_hold_ms",  "700", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_friendly_color = Cvar_Get("cl_vis_players_team_friendly_color", "#00ffff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_enemy_color    = Cvar_Get("cl_vis_players_team_enemy_color",    "#ff0000", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_fallback       = Cvar_Get("cl_vis_players_team_fallback",       "3",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_fallback->changed = vi_team_fallback_changed;
    vi_team_fallback_changed(cl_vis_players_team_fallback);
    cl_vis_players_team_hold_ms        = Cvar_Get("cl_vis_players_team_hold_ms",        "700",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_source         = Cvar_Get("cl_vis_players_team_source",         "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_players_team_source->changed = vi_team_source_changed;
    vi_team_source_changed(cl_vis_players_team_source);

    /* TZ 2026-06-01 — player part-tint cvars (Phase A foundation).  Master
     * OFF by default; all CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL like the rest
     * of cl_vis_players_*.  Defaults taken verbatim from the TZ "Proposed
     * cvars" section. */
    cl_vis_player_parts             = Cvar_Get("cl_vis_player_parts",             "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_head        = Cvar_Get("cl_vis_player_parts_head",        "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms        = Cvar_Get("cl_vis_player_parts_arms",        "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_torso       = Cvar_Get("cl_vis_player_parts_torso",       "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_legs        = Cvar_Get("cl_vis_player_parts_legs",        "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_weapon      = Cvar_Get("cl_vis_player_parts_weapon",      "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_source      = Cvar_Get("cl_vis_player_parts_source",      "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_source->changed = vi_player_parts_source_changed;
    if (cl_vis_player_parts_source->integer != 0 && cl_vis_player_parts_source->integer != 3)
        Cvar_SetByVar(cl_vis_player_parts_source, "0", FROM_CODE);
    cl_vis_player_parts_identity    = Cvar_Get("cl_vis_player_parts_identity",    "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_head_color  = Cvar_Get("cl_vis_player_parts_head_color",  "#ff00ff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_color  = Cvar_Get("cl_vis_player_parts_arms_color",  "#00ffff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_torso_color = Cvar_Get("cl_vis_player_parts_torso_color", "#00ffff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_legs_color  = Cvar_Get("cl_vis_player_parts_legs_color",  "#00ff00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_weapon_color= Cvar_Get("cl_vis_player_parts_weapon_color","#ffffff", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_weapon_source=Cvar_Get("cl_vis_player_parts_weapon_source","0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    if (cl_vis_player_parts_weapon_source->integer != 0
     && cl_vis_player_parts_weapon_source->integer != 1)
        Cvar_SetByVar(cl_vis_player_parts_weapon_source, "0", FROM_CODE);
    cl_vis_player_parts_alpha       = Cvar_Get("cl_vis_player_parts_alpha",       "0.35",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_brightness  = Cvar_Get("cl_vis_player_parts_brightness",  "1.0",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_fullbright  = Cvar_Get("cl_vis_player_parts_fullbright",  "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_replace_tint= Cvar_Get("cl_vis_player_parts_replace_tint","1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_no_shell    = Cvar_Get("cl_vis_player_parts_no_shell", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_mask_mode   = Cvar_Get("cl_vis_player_parts_mask_mode",   "1",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_legs_end    = Cvar_Get("cl_vis_player_parts_legs_end",    "0.43",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_head_start  = Cvar_Get("cl_vis_player_parts_head_start",  "0.86",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_softness    = Cvar_Get("cl_vis_player_parts_softness",    "0.035",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_z_min  = Cvar_Get("cl_vis_player_parts_arms_z_min",  "0.38",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_z_max  = Cvar_Get("cl_vis_player_parts_arms_z_max",  "0.78",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_side   = Cvar_Get("cl_vis_player_parts_arms_side",   "0.58",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_softness=Cvar_Get("cl_vis_player_parts_arms_softness","0.12",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_head_value  = Cvar_Get("cl_vis_player_parts_head_value",  "1.20",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_arms_value  = Cvar_Get("cl_vis_player_parts_arms_value",  "1.05",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_torso_value = Cvar_Get("cl_vis_player_parts_torso_value", "1.00",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_legs_value  = Cvar_Get("cl_vis_player_parts_legs_value",  "0.90",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_weapon_value= Cvar_Get("cl_vis_player_parts_weapon_value","1.10",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_view_weapon = Cvar_Get("cl_vis_player_parts_view_weapon", "0",       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_vis_player_parts_debug       = Cvar_Get("cl_vis_player_parts_debug",       "0",       0);
    for (int mi = 0; mi < VIS_PLAYER_PART_MODEL_COUNT; mi++) {
        for (int pi = 0; pi < VIS_PLAYER_PART_COUNT; pi++) {
            char name[MAX_QPATH];
            Q_snprintf(name, sizeof(name), "cl_vis_player_parts_%s_%s_color",
                       s_vis_player_part_model_names[mi],
                       s_vis_player_part_names[pi]);
            cl_vis_player_parts_model_color[mi][pi] =
                Cvar_Get(name, "global", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
            cl_vis_player_parts_model_color[mi][pi]->changed = vi_player_part_model_color_changed;
            if (!cl_vis_player_parts_model_color[mi][pi]->string[0])
                Cvar_SetByVar(cl_vis_player_parts_model_color[mi][pi], "global", FROM_CODE);
        }
    }

    // Init team state.
    memset(&s_team, 0, sizeof(s_team));
    s_team.local_team_id = -1;

    // Init duel tracker.
    s_duel.slots[0] = s_duel.slots[1] = -1;
    s_duel.count = 0;
    s_duel.committed = false;

    for (int i = 1; i < VI_COUNT; i++) {
        if (s_class_defs[i].cvar_enable)
            cl_vis_class_enable[i] = Cvar_Get(s_class_defs[i].cvar_enable, "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
        if (s_class_defs[i].cvar_color) {
            cl_vis_class_color[i] = Cvar_Get(s_class_defs[i].cvar_color,
                                             s_class_defs[i].default_color, CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
            cl_vis_class_color[i]->changed = vi_color_changed;
        }
    }

    Cmd_AddCommand("cl_vis_items_info", VI_ItemsInfo_f);
    /* Q2PRO-X 2026-04-26 perf-debug: counters + dump command for
     * isolating the highlight-FPS regression.  Zero overhead when
     * not used. */
    Cmd_AddCommand("vis_perf",       VI_PerfDump_f);
    Cmd_AddCommand("vis_perf_reset", VI_PerfReset_f);
    /* Q2PRO-X player-model color commands — console fallback for the
     * C-built `q2prox_vis_player_model_colors` editor. Accept a model
     * directory name (male/female/cyborg/...) plus either a #RRGGBB,
     * a preset name, or `reset`. */
    Cmd_AddCommand("cl_vis_player_models_info",         VI_PlayerModelsInfo_f);
    Cmd_AddCommand("cl_vis_player_model_color",        VI_PlayerModelColor_f);
    Cmd_AddCommand("cl_vis_player_model_colors_reset", VI_PlayerModelColorsReset_f);
    /* Heal any config-loaded `cl_vis_player_model_color_*` cvars
     * so the next autosave doesn't drop them. Initial population
     * of CVAR_Q2PROXCFG_LOCAL ensures they're visible to the
     * Q2PROX writer from the very first frame — no matter if the
     * user touches the menu or not. */
    VI_UpgradeLoadedModelColorCvars();
    s_colors_dirty = true;
}

void VI_Shutdown(void)
{
    Cmd_RemoveCommand("cl_vis_items_info");
    Cmd_RemoveCommand("cl_vis_player_models_info");
    Cmd_RemoveCommand("cl_vis_player_model_color");
    Cmd_RemoveCommand("cl_vis_player_model_colors_reset");
}

void VI_BuildCache(void)
{
    memset(symbol_cache,0,sizeof(symbol_cache));
    memset(symbol_state,0,sizeof(symbol_state));
    memset(s_model_class, 0, sizeof(s_model_class));
    memset(s_class_count, 0, sizeof(s_class_count));

    /* Invalidate the cached `deathmatch` cvar pointer — on rare
     * map / mod changes the game DLL can re-register the cvar with
     * a new pointer, so re-resolve on the next read. */
    vi_invalidate_dm_cache();

    for (int i = 2; i < cl.csr.max_models && i < MAX_VIS_MODELS; i++) {
        const char *name = cl.configstrings[cl.csr.models + i];
        if (!name || !name[0])
            continue;
        vis_item_class_t cls = VI_ClassifyPath(name);
        s_model_class[i] = cls;
        if (cls != VI_NONE)
            s_class_count[cls]++;
    }

    s_colors_dirty = true;
    Com_DPrintf("VI_BuildCache: classified %d health, %d armor, %d weapon, %d ammo, %d powerup, %d key models\n",
                s_class_count[VI_HEALTH_SMALL] + s_class_count[VI_HEALTH_MEDIUM] +
                s_class_count[VI_HEALTH_LARGE] + s_class_count[VI_HEALTH_MEGA],
                s_class_count[VI_ARMOR_SHARD] + s_class_count[VI_ARMOR_JACKET] +
                s_class_count[VI_ARMOR_COMBAT] + s_class_count[VI_ARMOR_BODY] +
                s_class_count[VI_ARMOR_SCREEN] + s_class_count[VI_ARMOR_SHIELD],
                s_class_count[VI_WEAPON_SHOTGUN] + s_class_count[VI_WEAPON_SSHOTGUN] +
                s_class_count[VI_WEAPON_MACHINEGUN] + s_class_count[VI_WEAPON_CHAINGUN] +
                s_class_count[VI_WEAPON_GRENADE] + s_class_count[VI_WEAPON_ROCKET] +
                s_class_count[VI_WEAPON_HYPERBLASTER] + s_class_count[VI_WEAPON_RAILGUN] +
                s_class_count[VI_WEAPON_BFG],
                s_class_count[VI_AMMO],
                s_class_count[VI_POWERUP], s_class_count[VI_KEY]);
}

void VI_UpdateModelClass(int modelindex)
{
    if (modelindex < 2 || modelindex >= MAX_VIS_MODELS)
        return;
    const char *name = cl.configstrings[cl.csr.models + modelindex];
    memset(&symbol_cache[modelindex],0,sizeof(symbol_cache[modelindex]));
    vis_item_class_t old_cls = s_model_class[modelindex];
    vis_item_class_t new_cls = VI_ClassifyPath(name);
    if (old_cls != new_cls) {
        if (old_cls != VI_NONE) s_class_count[old_cls]--;
        if (new_cls != VI_NONE) s_class_count[new_cls]++;
        s_model_class[modelindex] = new_cls;
    }
}

vis_item_class_t VI_Classify(int modelindex)
{
    if (modelindex < 0 || modelindex >= MAX_VIS_MODELS)
        return VI_NONE;
    return s_model_class[modelindex];
}

bool VI_IsEnabled(void)
{
    if (cl_esports_mode == ESPORTS_MAXIMUM || !cl_vis_enable || !cl_vis_enable->integer)
        return false;
    if (!cl_vis_items || !cl_vis_items->integer)
        return false;

    // Single-player gate.
    if (cl.maxclients <= 1 && (!cl_vis_singleplayer || !cl_vis_singleplayer->integer))
        return false;

    return true;
}

static bool VI_IsWeaponClass(vis_item_class_t cls)
{
    return cls >= VI_WEAPON_SHOTGUN && cls <= VI_WEAPON_BFG;
}

bool VI_ShouldHighlight(vis_item_class_t cls)
{
    if (cls <= VI_NONE || cls >= VI_COUNT)
        return false;
    // Master weapon gate.
    if (VI_IsWeaponClass(cls) && (!cl_vis_weapons || !cl_vis_weapons->integer))
        return false;
    if (!cl_vis_class_enable[cls] || !cl_vis_class_enable[cls]->integer)
        return false;
    return true;
}

/* Public read-only getter for the parsed class color. Independent of
 * VI_ShouldHighlight — adaptive timer/analytics features borrow the
 * highlight palette even when the highlight system itself is off for
 * that class, or when items master gate is disabled. */
bool VI_GetItemClassColor(vis_item_class_t cls, color_t *out)
{
    if (!out)
        return false;
    if (cls <= VI_NONE || cls >= VI_COUNT)
        return false;
    if (s_colors_dirty)
        VI_RefreshColors();
    *out = s_class_rgba[cls];
    return true;
}

/* Public read-only resolver for the player-highlight colour assigned
 * to a client slot. Mirrors VI_AddPlayerHighlight()'s mode dispatch
 * (team / duel / FFA / model / all) without emitting any draw work.
 * Used by demo analytics adaptive trail colouring so each player's
 * movement samples take their slot's highlight colour. */
bool VI_GetPlayerSlotColor(int slot, color_t *out)
{
    if (!out) return false;
    if (slot < 0 || slot >= MAX_CLIENTS) return false;
    if (PA_Color(slot, out)) return true;

    int entnum = slot + 1;
    int mode = cl_vis_players_mode ? cl_vis_players_mode->integer : VIS_PLAYER_MODE_FFA;

    /* Resolve effective mode the same way VI_AddPlayerHighlight does. */
    int effective_mode = mode;
    if (mode == VIS_PLAYER_MODE_AUTO) {
        if (s_team.committed)
            effective_mode = VIS_PLAYER_MODE_TEAM;
        else if (s_duel.committed)
            effective_mode = VIS_PLAYER_MODE_DUEL;
        else
            effective_mode = cl_vis_players_auto_fallback
                ? Q_clip(cl_vis_players_auto_fallback->integer,
                         VIS_PLAYER_MODE_ALL, VIS_PLAYER_MODE_FFA)
                : VIS_PLAYER_MODE_FFA;
    }
    if (mode == VIS_PLAYER_MODE_DUEL && !s_duel.committed)
        effective_mode = VIS_PLAYER_MODE_ALL;
    if (mode == VIS_PLAYER_MODE_TEAM && !s_team.committed) {
        int fb = cl_vis_players_team_fallback
            ? Q_clip(cl_vis_players_team_fallback->integer,
                     VIS_PLAYER_MODE_ALL, VIS_PLAYER_MODE_DUEL)
            : VIS_PLAYER_MODE_DUEL;
        effective_mode = fb;
        if (effective_mode == VIS_PLAYER_MODE_DUEL && !s_duel.committed)
            effective_mode = VIS_PLAYER_MODE_ALL;
    }

    color_t color;
    if (effective_mode == VIS_PLAYER_MODE_OFF) {
        /* Even when player-highlight rendering is OFF, adaptive trail
         * still wants a per-slot colour. Fall through to FFA so each
         * slot gets a stable distinct colour from the palette. */
        color = s_ffa_palette[slot % FFA_PALETTE_SIZE];
    } else if (effective_mode == VIS_PLAYER_MODE_TEAM) {
        if (!VI_GetTeamColor(entnum, &color))
            return false;
    } else if (effective_mode == VIS_PLAYER_MODE_DUEL) {
        if (!VI_GetDuelColor(entnum, &color))
            return false;
    } else if (effective_mode == VIS_PLAYER_MODE_FFA) {
        color = s_ffa_palette[slot % FFA_PALETTE_SIZE];
    } else if (effective_mode == VIS_PLAYER_MODE_MODEL
            || effective_mode == VIS_PLAYER_MODE_MODEL_PARTS) {
        extern const char *MSO_EffectiveModelName(int slot);
        const char *mname = MSO_EffectiveModelName(slot);
        if ((!mname || !*mname) && slot < MAX_CLIENTS)
            mname = cl.clientinfo[slot].model_name;
        if ((!mname || !*mname) && cl.baseclientinfo.model_name[0])
            mname = cl.baseclientinfo.model_name;
        if (mname && *mname) {
            VI_GetPlayerModelColor(mname, &color, NULL);
        } else {
            color = s_ffa_palette[slot % FFA_PALETTE_SIZE];
        }
    } else {
        /* ALL */
        color.u32 = MakeColor(102, 255, 255, 255);
        if (cl_vis_players_color)
            VI_ParseColor(cl_vis_players_color->string, &color);
    }

    *out = color;
    return true;
}

/* Session-only VISHL acceptance fixture.  It reuses the map-registered combat
 * armour model so MD2/MD5 selection and all material paths are the real product
 * paths, but presents a fixed pose at a fixed camera-relative location.  This
 * makes style-composition screenshots and long temporal sequences comparable
 * without injecting input or moving the user's window to the foreground. */
void VI_AddHighlightFixture(void)
{
    static bool missing_model_reported;
    static bool active_reported;

    if (!cl_vis_highlight_fixture || !cl_vis_highlight_fixture->integer) {
        active_reported = false;
        missing_model_reported = false;
        return;
    }

    qhandle_t model = 0;
    for (int i = 2; i < cl.csr.max_models && i < MAX_MODELS; i++) {
        if (s_model_class[i] == VI_ARMOR_COMBAT && cl.model_draw[i]) {
            model = cl.model_draw[i];
            break;
        }
    }
    if (!model) {
        if (!missing_model_reported) {
            Com_Printf("VISHL fixture: combat armour model is not registered on this map\n");
            missing_model_reported = true;
        }
        return;
    }

    entity_t ent;
    memset(&ent, 0, sizeof(ent));
    VectorMA(cl.refdef.vieworg, 96.0f, cl.v_forward, ent.origin);
    VectorMA(ent.origin, -10.0f, cl.v_up, ent.origin);
    VectorCopy(ent.origin, ent.oldorigin);
    ent.angles[YAW] = 135.0f;
    ent.model = model;
    ent.alpha = 1.0f;
    ent.flags = RF_FULLBRIGHT | RF_NOSHADOW;

    V_AddEntity(&ent);
    VI_AddHighlightEntity(&ent, VI_ARMOR_COMBAT);

    if (!active_reported) {
        Com_Printf("VISHL fixture: fixed combat armour active\n");
        active_reported = true;
    }
}

void VI_AddHighlightEntity(const entity_t *original, vis_item_class_t cls)
{
    entity_t bloom_original = *original;
    bloom_original.bloom_category = VI_BloomCategory(cls);
    original = &bloom_original;
    /* Q2PRO-X 2026-04-26 perf: count this entity even if brightness=0
     * causes us to bail below — `items_classified` should reflect what
     * the per-entity loop sent down the highlight path. */
    s_vi_perf_cur.items_classified++;

    const vi_item_style_t settings = VI_ItemStyle(cls);
    const int style = settings.style;
    const color_t base_color = settings.base, color = settings.color;
    const float brightness = settings.brightness, emit_alpha = settings.emit;
    const float sscale = settings.scale, shell_alpha = settings.shell, tint_alpha = settings.tint;
    if (brightness <= 0.0f)
        return;

    // Helper to set shell flags for renderer compatibility.
    #define SET_SHELL_BITS(ent, c) do { \
        if ((c).u8[0] >= (c).u8[1] && (c).u8[0] >= (c).u8[2]) \
            (ent).flags |= RF_SHELL_RED; \
        else if ((c).u8[1] >= (c).u8[2]) \
            (ent).flags |= RF_SHELL_GREEN; \
        else \
            (ent).flags |= RF_SHELL_BLUE; \
    } while(0)

    /* Q2PRO-X 2026-04-26 perf: when style=3 (shell+tint), emit a SINGLE
     * RF_VIS_COMBINED entity so mesh.c can run both passes after one
     * cull / model lookup / frame setup / uniform upload.  Reduces the
     * per-overlay-entity setup work (cull, buffer-bind, matrix,
     * weaponmodel/depthhack).  Submitting two separate entities and
     * hoping the qsort keeps them adjacent doesn't work (view.c qsort
     * isn't stable + comparator doesn't preserve overlay pairing).
     *
     * Style 1 (shell only) and style 2 (tint only) keep emitting a
     * single entity as before — no benefit from combining when only
     * one pass exists.
     *
     * Q2PRO-X 2026-05-15 perf — P1 dense-pickup highlights regression
     * fix (TZ tz_2026-05-15_post_avfx_highlights_legacy_perf_ru.md §4
     * + Codex review).  P0 decomposition pinned the brightness>1
     * additive emit pair as ~80% of the items-only overhead at PO's
     * dense cluster: two extra V_AddEntity submissions per item, each
     * paying full cull / setup / state-bit resolution even though
     * model / origin / angles / scale / frame are identical to the
     * combined base entity.  When the legacy path is selected
     * (`cl_vis_overlay_batch == 0`) and brightness > 1 produces a
     * nonzero emit alpha, fold the two additive entities onto the
     * combined entity via RF_VIS_EMIT_COMBINED + vis_emit_* metadata;
     * mesh.c::GL_DrawAliasModel runs them as PASS 3 + PASS 4 in the
     * existing combined branch, amortising the per-entity host cost
     * across all four passes.  Visual must be byte-identical to the
     * legacy two-entity path (same blend modes, same shell scale,
     * same colour, same alphas, same pass order base shell -> base
     * tint -> additive shell -> additive tint).
     *
     * The V_AddVisOverlay queue path (`cl_vis_overlay_batch != 0`)
     * does NOT carry emit metadata and stays on the legacy separate-
     * entity additive path below — PO rejected batch=1 as visual
     * baseline anyway. */
    if (style == VIS_STYLE_SHELL_TINT) {
        /* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.
         *
         * When `cl_vis_overlay_batch` is enabled, route this shell+tint
         * highlight into the dedicated overlay queue (V_AddVisOverlay)
         * instead of as an RF_VIS_COMBINED entity.  Refresh consumes
         * refdef.vis_overlays inside R_RenderFrame and (Phase 2)
         * drains them through the legacy per-overlay path for visual
         * parity validation; (Phase 3) will replace the drain with
         * a bucketed glDrawElementsInstanced path.
         *
         * Player highlights, additive emit (brightness>1), and styles
         * 1/2 (single-pass) all stay on the legacy V_AddEntity path
         * regardless of the cvar — Phase 2 scope is intentionally
         * narrow per ChatGPT review. */
        extern cvar_t *cl_vis_overlay_batch;
        bool use_overlay_queue = cl_vis_overlay_batch
                              && cl_vis_overlay_batch->integer != 0;

        if (use_overlay_queue) {
            r_vis_overlay_t ov;
            memset(&ov, 0, sizeof(ov));
            ov.model        = original->model;
            ov.skin         = original->skin;
            ov.skinnum      = original->skinnum;
            ov.frame        = original->frame;
            ov.oldframe     = original->oldframe;
            ov.backlerp     = original->backlerp;
            VectorCopy(original->origin,    ov.origin);
            VectorCopy(original->oldorigin, ov.oldorigin);
            VectorCopy(original->angles,    ov.angles);
            ov.scale        = original->scale;
            ov.cull_scale   = original->cull_scale;
            ov.shell_rgba   = base_color;
            ov.shell_alpha  = shell_alpha;
            ov.shell_scale  = sscale;
            ov.tint_rgba    = base_color;
            ov.tint_alpha   = tint_alpha;
            ov.bloom_gain   = brightness;
            ov.bloom_category = VI_BloomCategory(cls);
            ov.model_group  = original->model_group;
            ov.weaponmodel  = (original->flags & RF_WEAPONMODEL) != 0;
            ov.depthhack    = (original->flags & RF_DEPTHHACK)   != 0;
            ov.item_pose    = original->item_pose;  /* same pose as its owner */
            V_AddVisOverlay(&ov);
            s_vi_perf_cur.item_shell_drawn++;
            s_vi_perf_cur.item_tint_drawn++;
        } else {
            entity_t combined = *original;
            combined.vis_bloom_gain = brightness;
            combined.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            combined.flags = RF_TRANSLUCENT | RF_VIS_COMBINED;
            /* SHELL pass parameters (rgba/alpha/scale + RF_SHELL_* color hint). */
            combined.rgba = base_color;
            SET_SHELL_BITS(combined, base_color);
            combined.vis_shell_scale = sscale;
            combined.vis_shell_alpha = shell_alpha;
            /* TINT pass parameters. */
            combined.vis_tint_rgba   = base_color;
            combined.vis_tint_alpha  = tint_alpha;
            /* `alpha` field is unused for COMBINED but set defensively. */
            combined.alpha = shell_alpha;
            /* Q2PRO-X 2026-05-15 perf — RF_VIS_EMIT_COMBINED P1 fold-in.
             * When brightness>1 produces a usable emit alpha, attach
             * the additive emit metadata directly to this combined
             * entity instead of submitting two extra additive
             * entities below.  emit_alpha math mirrors the legacy
             * block: shell-pass alpha == emit_alpha, tint-pass alpha
             * == clamp(emit_alpha * 0.35, 0, 0.8), colour == undimmed
             * class colour (which equals base_color at the
             * brightness levels where emit_alpha is nonzero — emit
             * requires brightness > ~1.04, at which point base_gain
             * is already clipped to 1.0 above, so base_color == color
             * here).  The SHELL_BITS already set on `combined` apply
             * to the additive shell sub-pass too — colour-dominant
             * primary is the same for the undimmed colour. */
            if (emit_alpha > 0.01f) {
                combined.flags |= RF_VIS_EMIT_COMBINED;
                combined.vis_emit_rgba        = color;
                combined.vis_emit_shell_alpha = emit_alpha;
                combined.vis_emit_tint_alpha  = Q_clipf(emit_alpha * 0.35f, 0.0f, 0.8f);
                s_vi_perf_cur.item_emit_combined_entities++;
            }
            V_AddEntity(&combined);
            s_vi_perf_cur.item_shell_drawn++;
            s_vi_perf_cur.item_tint_drawn++;
        }
    } else if (style == VIS_STYLE_SHELL) {
        // Shell-only style: single entity, legacy path.
        entity_t shell = *original;
        shell.vis_bloom_gain = brightness;
        shell.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
        shell.flags = RF_TRANSLUCENT | RF_VIS_SHELL;
        shell.rgba = base_color;
        SET_SHELL_BITS(shell, base_color);
        shell.vis_shell_scale = sscale;
        shell.alpha = shell_alpha;
        V_AddEntity(&shell);
        s_vi_perf_cur.item_shell_drawn++;
    } else if (style == VIS_STYLE_TINT) {
        // Tint-only style: single entity, legacy path.
        entity_t tint = *original;
        tint.vis_bloom_gain = brightness;
        tint.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
        tint.flags = RF_TRANSLUCENT | RF_ENTITY_COLOR | RF_VIS_TINT;
        tint.rgba = base_color;
        tint.alpha = tint_alpha;
        V_AddEntity(&tint);
        s_vi_perf_cur.item_tint_drawn++;
    }

    /* Emissive (additive) glow when brightness>1.
     *
     * Q2PRO-X 2026-05-15 perf — for style VIS_STYLE_SHELL_TINT on the
     * accepted legacy path (`cl_vis_overlay_batch 0`), the emit pair
     * is folded onto the combined entity above via RF_VIS_EMIT_COMBINED
     * and runs as PASS 3 + PASS 4 inside mesh.c's shared setup.  Detect
     * that and skip the legacy two-entity submission so we don't draw
     * the additive pair twice.
     *
     * SHELL-only and TINT-only styles (1 / 2) keep the legacy two-
     * entity path: only one base pass exists for those, so there is
     * no combined entity to fold the emit onto.  The overlay-queue
     * batch path (cl_vis_overlay_batch != 0) also keeps the legacy
     * path — its queue record doesn't carry emit metadata. */
    extern cvar_t *cl_vis_overlay_batch;
    bool emit_folded_into_combined = (style == VIS_STYLE_SHELL_TINT)
                                  && cl_vis_overlay_batch
                                  && cl_vis_overlay_batch->integer == 0
                                  && emit_alpha > 0.01f;

    if (emit_alpha > 0.01f && !emit_folded_into_combined) {
        if (style == VIS_STYLE_SHELL || style == VIS_STYLE_SHELL_TINT) {
            entity_t emit = *original;
            emit.vis_bloom_gain = brightness;
            emit.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            emit.flags = RF_VIS_ADDITIVE | RF_VIS_SHELL;
            emit.rgba = color;
            SET_SHELL_BITS(emit, color);
            emit.vis_shell_scale = sscale;
            emit.alpha = emit_alpha;
            V_AddEntity(&emit);
            s_vi_perf_cur.item_emit_drawn++;
        }
        if (style == VIS_STYLE_TINT || style == VIS_STYLE_SHELL_TINT) {
            entity_t emit = *original;
            emit.vis_bloom_gain = brightness;
            emit.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            emit.flags = RF_VIS_ADDITIVE | RF_ENTITY_COLOR | RF_VIS_TINT;
            emit.rgba = color;
            emit.alpha = Q_clipf(emit_alpha * 0.35f, 0.0f, 0.8f);
            V_AddEntity(&emit);
            s_vi_perf_cur.item_emit_drawn++;
        }
    }

    #undef SET_SHELL_BITS
}

float VI_GetItemScale(vis_item_class_t cls)
{
    if (cls <= VI_NONE || cls >= VI_COUNT)
        return 1.0f;
    if (cl_esports_mode == ESPORTS_MAXIMUM || !cl_vis_enable || !cl_vis_enable->integer)
        return 1.0f;

    float scale;
    if (VI_IsWeaponClass(cls)) {
        if (!cl_vis_weapons || !cl_vis_weapons->integer)
            return 1.0f;
        scale = cl_vis_weapons_scale ? Q_clipf(cl_vis_weapons_scale->value, 0.1f, 5.0f) : 1.0f;
    } else {
        if (!cl_vis_items || !cl_vis_items->integer)
            return 1.0f;
        scale = cl_vis_items_scale ? Q_clipf(cl_vis_items_scale->value, 0.1f, 5.0f) : 1.0f;
    }

    /* Multiplayer safety: clamp item/weapon model scale to <= 1.0
     * on a real server to prevent pickups protruding through
     * geometry. Demo playback lifts the clamp — see matching
     * comment on the shell-scale clamp above. Pickups larger than
     * stock are a legitimate visibility aid while watching. */
    if (scale > 1.0f && cl.maxclients > 1 && !Q2PROX_DemoVisualActive())
        scale = 1.0f;

    return scale;
}

/*
===============
VI_GetPlayerScale

Q2PRO-X player model scale boost. Returns the multiplier to apply
to player entity ent.scale before submission. Returns 1.0 (stock
size) in any context where the boost must not be applied:

  - deathmatch 1 (live competitive server: visibility parity rule)
  - any multiplayer session that is NOT a demo (cl.maxclients > 1
    AND Q2PROX_DemoVisualActive() == false)

Applied only in:
  - single-player (cl.maxclients == 1, deathmatch 0)
  - demo playback (.dm2 / .mvd2), regardless of the recording's
    deathmatch setting — the user is watching, not competing.
===============
*/
float VI_GetPlayerScale(void)
{
    if (!cl_vis_players_scale)
        return 1.0f;

    /* Master gate: "enable highlighting" off => EVERYTHING in this
     * menu (items, weapons, players — scale boosts AND color
     * highlights) is disabled. Same semantics as VI_GetItemScale. */
    if (cl_esports_mode == ESPORTS_MAXIMUM || !cl_vis_enable || !cl_vis_enable->integer)
        return 1.0f;

    /* "Player highlighting" off => player-side of the highlights
     * page is inert, including scale. Keeps the toggle honest:
     * one switch disables EVERY player-specific visual, scale
     * included. */
    if (!cl_vis_players || !cl_vis_players->integer)
        return 1.0f;

    float scale = Q_clipf(cl_vis_players_scale->value, 0.1f, 5.0f);

    /* Tolerance around 1.0 — slider drift / float round-trip via
     * config writes can leave us with 0.9999 or 1.00003. Snap to
     * exact 1.0 so the caller's `if (player_scale != 1.0f)` fast
     * path skips cleanly and no stealth scaling happens at the
     * "default" slider position. */
    if (fabsf(scale - 1.0f) < 0.001f)
        return 1.0f;

    /* Demo playback: always honour the cvar (even if the recorded
     * match was deathmatch 1). User is watching, not competing. */
    if (Q2PROX_DemoVisualActive())
        return scale;

    /* Live server or local game: gate on deathmatch. Any deathmatch
     * mode >= 1 forces stock size regardless of the cvar. */
    if (vi_deathmatch_integer() >= 1)
        return 1.0f;

    /* Non-deathmatch multiplayer (coop etc.) — still treat as a live
     * shared session; stock size keeps the game honest. SP has
     * cl.maxclients == 1 and reaches here with the boost applied. */
    if (cl.maxclients > 1)
        return 1.0f;

    return scale;
}

// =========================================================================
// Team source adapter
// =========================================================================

// Derive a team ID from a skin name. Returns -1 if unrecognizable.
static int VI_SkinTeamId(const char *skin_name)
{
    if (!skin_name || !skin_name[0])
        return -1;
    // Common team skin naming: contains "red", "blue", "team1", "team2"
    if (Q_stristr(skin_name, "red") || Q_stristr(skin_name, "team1"))
        return 0;
    if (Q_stristr(skin_name, "blue") || Q_stristr(skin_name, "team2"))
        return 1;
    return -1;
}

// Build a team key from model+skin for grouping.
static void VI_TeamKey(int slot, char *out, size_t size)
{
    Q_snprintf(out, size, "%s/%s",
               cl.clientinfo[slot].model_name,
               cl.clientinfo[slot].skin_name);
}

// OpenTDM adapter: uses skin-based team detection.
// Strategy 1: explicit red/blue/team1/team2 in skin name.
// Strategy 2: group players by identical model/skin — if exactly 2 groups, that's 2 teams.
static bool VI_TeamSource_OpenTDM(void)
{
    int src = cl_vis_players_team_source ? cl_vis_players_team_source->integer : 0;
    if (src == 2 && Q_stricmp(cl.gamedir, "opentdm"))
        return false;

    int local_slot = cl.frame.clientNum;
    int new_player_team[MAX_CLIENTS];
    memset(new_player_team, 0, sizeof(new_player_team));

    // Strategy 1: explicit red/blue skin names.
    {
        int local_team = VI_SkinTeamId(cl.clientinfo[local_slot].skin_name);
        bool is_spectator = (local_team < 0);
        int team_counts[2] = {0, 0};
        int classified = 0;

        for (int i = 0; i < cl.maxclients && i < MAX_CLIENTS; i++) {
            if (!cl.clientinfo[i].name[0])
                continue;
            int tid = VI_SkinTeamId(cl.clientinfo[i].skin_name);
            if (tid < 0)
                continue;
            classified++;
            team_counts[tid]++;
            if (is_spectator)
                new_player_team[i] = (tid == 0) ? VIS_TEAM_FRIENDLY : VIS_TEAM_ENEMY;
            else
                new_player_team[i] = (tid == local_team) ? VIS_TEAM_FRIENDLY : VIS_TEAM_ENEMY;
        }

        if (classified >= 2 && team_counts[0] > 0 && team_counts[1] > 0)
            goto commit;
    }

    // Strategy 2: group by identical model/skin.
    // Collect unique team keys and assign team IDs.
    {
        char keys[MAX_CLIENTS][MAX_QPATH * 2];
        char unique_keys[2][MAX_QPATH * 2];
        int  player_group[MAX_CLIENTS];
        int  num_unique = 0;
        int  active_count = 0;

        memset(player_group, -1, sizeof(player_group));

        for (int i = 0; i < cl.maxclients && i < MAX_CLIENTS; i++) {
            if (!cl.clientinfo[i].name[0])
                continue;
            VI_TeamKey(i, keys[i], sizeof(keys[i]));
            active_count++;

            // Find or add unique key.
            int gid = -1;
            for (int u = 0; u < num_unique; u++) {
                if (!Q_stricmp(keys[i], unique_keys[u])) {
                    gid = u;
                    break;
                }
            }
            if (gid < 0) {
                if (num_unique >= 2) {
                    // More than 2 distinct groups — not a clean 2-team split.
                    return false;
                }
                gid = num_unique;
                Q_strlcpy(unique_keys[num_unique], keys[i], sizeof(unique_keys[0]));
                num_unique++;
            }
            player_group[i] = gid;
        }

        // Need exactly 2 groups, each with at least 1 player.
        if (num_unique != 2 || active_count < 2)
            return false;

        // Assign friendly/enemy relative to local player's group.
        int local_group = player_group[local_slot];
        bool is_spectator = (local_group < 0);

        for (int i = 0; i < cl.maxclients && i < MAX_CLIENTS; i++) {
            if (player_group[i] < 0)
                continue;
            if (is_spectator)
                new_player_team[i] = (player_group[i] == 0) ? VIS_TEAM_FRIENDLY : VIS_TEAM_ENEMY;
            else
                new_player_team[i] = (player_group[i] == local_group) ? VIS_TEAM_FRIENDLY : VIS_TEAM_ENEMY;
        }
    }

commit:

    // Check if mapping changed.
    bool changed = false;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (new_player_team[i] != s_team.player_team[i]) {
            changed = true;
            break;
        }
    }

    if (changed) {
        memcpy(s_team.player_team, new_player_team, sizeof(s_team.player_team));
        s_team.local_team_id = 0;  // updated by strategy that committed
        s_team.stable_since = cls.realtime;
        s_team.committed = false;
    }

    s_team.strong = true;
    return true;
}

// Update team source state — called once per frame.
void VI_UpdateTeamSource(void)
{
    int src = cl_vis_players_team_source ? cl_vis_players_team_source->integer : 0;
    int mode = cl_vis_players_mode ? cl_vis_players_mode->integer : 0;

    // Only run if team or auto mode is active.
    if (mode != 5 && mode != 4) {
        s_team.strong = false;
        s_team.committed = false;
        return;
    }

    if (src == 0) {
        s_team.strong = false;
        s_team.committed = false;
        return;
    }

    bool resolved = false;

    if (src == 1) {
        // Auto: try OpenTDM first (only adapter for now).
        resolved = VI_TeamSource_OpenTDM();
    } else if (src == 2) {
        // Forced OpenTDM.
        resolved = VI_TeamSource_OpenTDM();
    }

    if (!resolved) {
        s_team.strong = false;
        s_team.committed = false;
        return;
    }

    // Check hold time.
    int hold_ms = cl_vis_players_team_hold_ms ? Q_clip(cl_vis_players_team_hold_ms->integer, 100, 3000) : 700;
    if (!s_team.committed && s_team.strong &&
        (cls.realtime - s_team.stable_since >= (unsigned)hold_ms)) {
        s_team.committed = true;
    }
}

static bool VI_GetTeamColor(int entnum, color_t *out)
{
    if (!s_team.committed)
        return false;

    int slot = (entnum - 1) & 0xff;
    if (slot >= MAX_CLIENTS)
        return false;

    int team = s_team.player_team[slot];
    if (team == VIS_TEAM_FRIENDLY) {
        color_t c = { .u32 = MakeColor(51, 204, 255, 255) };
        if (cl_vis_players_team_friendly_color)
            VI_ParseColor(cl_vis_players_team_friendly_color->string, &c);
        *out = c;
        return true;
    }
    if (team == VIS_TEAM_ENEMY) {
        color_t c = { .u32 = MakeColor(255, 68, 68, 255) };
        if (cl_vis_players_team_enemy_color)
            VI_ParseColor(cl_vis_players_team_enemy_color->string, &c);
        *out = c;
        return true;
    }

    return false;
}

// =========================================================================
// Duel candidate tracking
// =========================================================================

// Called once per frame before entity processing to update duel state.
void VI_UpdateDuelTracker(void)
{
    int mode = cl_vis_players_mode ? cl_vis_players_mode->integer : 0;
    if (mode < 3) {
        s_duel.committed = false;
        return;
    }

    int local_slot = cl.frame.clientNum;
    unsigned now = cls.realtime;

    // Step 1: Update roster — mark currently visible player slots.
    for (int pnum = 0; pnum < cl.frame.numEntities; pnum++) {
        int i = (cl.frame.firstEntity + pnum) & PARSE_ENTITIES_MASK;
        const centity_state_t *s1 = &cl.entityStates[i];
        if (s1->modelindex != MODELINDEX_PLAYER)
            continue;
        int slot = (s1->number - 1) & 0xff;
        if (slot < MAX_CLIENTS)
            s_roster_last_seen[slot] = now;
    }

    // Step 2: Build recent roster (slots seen within window, excluding self).
    int roster[MAX_CLIENTS];
    int roster_size = 0;
    bool is_spectator = true;

    for (int slot = 0; slot < MAX_CLIENTS && roster_size < MAX_CLIENTS; slot++) {
        if (slot == local_slot) {
            // If self was seen recently, we're not spectating.
            if (s_roster_last_seen[slot] && now - s_roster_last_seen[slot] < ROSTER_WINDOW_MS)
                is_spectator = false;
            continue;
        }
        if (s_roster_last_seen[slot] && now - s_roster_last_seen[slot] < ROSTER_WINDOW_MS)
            roster[roster_size++] = slot;
    }

    // Step 3: Determine expected candidate count from recent roster.
    int expected = is_spectator ? 2 : 1;

    // If recent roster is larger than duel expectation → not a duel.
    if (roster_size != expected) {
        s_duel.committed = false;
        s_duel.stable_since = now;
        s_duel.count = 0;
        return;
    }

    // Step 4: Check if roster matches tracker's candidate set.
    bool match = (roster_size == s_duel.count);
    if (match) {
        for (int a = 0; a < roster_size && match; a++) {
            bool found = false;
            for (int b = 0; b < s_duel.count; b++)
                if (roster[a] == s_duel.slots[b]) { found = true; break; }
            if (!found) match = false;
        }
    }

    if (!match) {
        s_duel.count = min(roster_size, MAX_DUEL_CANDIDATES);
        for (int j = 0; j < s_duel.count; j++)
            s_duel.slots[j] = roster[j];
        s_duel.stable_since = now;
        s_duel.committed = false;
        return;
    }

    // Step 5: Set matches — check hold time.
    int hold_ms = cl_vis_players_duel_hold_ms ? Q_clip(cl_vis_players_duel_hold_ms->integer, 100, 3000) : 700;
    if (!s_duel.committed && (now - s_duel.stable_since >= (unsigned)hold_ms)) {
        s_duel.committed = true;
        if (s_duel.count == 2 && s_duel.slots[0] > s_duel.slots[1]) {
            int tmp = s_duel.slots[0];
            s_duel.slots[0] = s_duel.slots[1];
            s_duel.slots[1] = tmp;
        }
    }
}

// Get the duel color for a specific player entity, or return false if not in duel.
static bool VI_GetDuelColor(int entnum, color_t *out)
{
    if (!s_duel.committed)
        return false;

    int slot = (entnum - 1) & 0xff;

    if (slot == s_duel.slots[0]) {
        color_t c = { .u32 = MakeColor(255, 255, 51, 255) };
        if (cl_vis_players_duel_primary_color)
            VI_ParseColor(cl_vis_players_duel_primary_color->string, &c);
        *out = c;
        return true;
    }
    if (s_duel.count == 2 && slot == s_duel.slots[1]) {
        color_t c = { .u32 = MakeColor(51, 204, 255, 255) };
        if (cl_vis_players_duel_secondary_color)
            VI_ParseColor(cl_vis_players_duel_secondary_color->string, &c);
        *out = c;
        return true;
    }

    return false;
}

/*
=============================================================================
Player model color overrides (mode 6 = model)

The mode colors each player entity from its resolved player-model directory
name (male / female / cyborg / custom `players/<x>`). Two storage tiers:

  1. Explicit override: dynamic cvar `cl_vis_player_model_color_<sanitized>`
     with a `#RRGGBB` value. Registered lazily as
     `CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL` so it routes through the normal
     Q2PRO-X local cfg flow (and through the demo_visual cfg branch while
     a demo is playing). Empty string = "no override".

  2. Automatic palette fallback: deterministic hash of the model name into
     `s_ffa_palette[]`. Ensures mode 6 is usable immediately without any
     user tuning.

We do NOT create a cvar for every installed model when the menu opens; that
would spam the mod-local cfg with default entries. A cvar is created/
upgraded only when (a) the config load path sees a `set` line with that
name, or (b) the user actively changes a color for that model.
=============================================================================
*/

/* Sanitize a model directory name into a cvar-name-safe suffix.
 * Writes into `out` a lower-case [a-z0-9_] string derived from `model`.
 * Returns false (and does not write) if `model` is empty, contains path
 * separators, or sanitizes to zero characters. Output is NUL-terminated. */
static bool vi_sanitize_model_name(const char *model, char *out, size_t size)
{
    if (!model || !*model || !out || size < 2)
        return false;

    // Reject anything with path separators up front — otherwise
    // `players/../foo` could create bizarre cvar names.
    for (const char *p = model; *p; p++) {
        if (*p == '/' || *p == '\\')
            return false;
    }

    size_t out_pos = 0;
    for (const char *p = model; *p && out_pos + 1 < size; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '_')
            out[out_pos++] = (char)c;
        else
            out[out_pos++] = '_';
    }
    out[out_pos] = '\0';

    return out_pos > 0;
}

/* Build the dynamic cvar name for a model. Returns false on any
 * sanitize failure (empty / path-separator / truncation). */
bool VI_PlayerModelColorCvarName(const char *model, char *out, size_t size)
{
    if (!out || size == 0)
        return false;
    out[0] = '\0';

    char suffix[MAX_QPATH];
    if (!vi_sanitize_model_name(model, suffix, sizeof(suffix)))
        return false;

    int n = Q_snprintf(out, size, VIS_PLAYER_MODEL_COLOR_PREFIX "%s", suffix);
    return (n > 0 && (size_t)n < size);
}

/* Deterministic hash of a model name into the FFA palette. Case-insensitive
 * so casing drift between mods (Male vs male) resolves to the same color. */
static color_t vi_model_auto_color(const char *model)
{
    if (!model || !*model)
        return s_ffa_palette[0];
    uint32_t hash = 2166136261u;    // FNV-1a basis
    for (const char *p = model; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        hash ^= c;
        hash *= 16777619u;
    }
    return s_ffa_palette[hash % FFA_PALETTE_SIZE];
}

/* Look up the effective color for a player-model name.
 *
 * `out_color` receives the final color.
 * `has_override` (optional) receives `true` if an explicit dynamic
 *                 cvar with a parseable value was used, `false` if we
 *                 fell back to the auto palette.
 *
 * Does NOT create or upgrade cvars on miss — this is read-only. */
bool VI_GetPlayerModelColor(const char *model, color_t *out_color, bool *has_override)
{
    if (has_override) *has_override = false;
    if (!out_color)   return false;

    // Auto-palette baseline first; override (if any) overwrites.
    *out_color = vi_model_auto_color(model);
    if (!model || !*model)
        return true;

    char cvar_name[MAX_QPATH];
    if (!VI_PlayerModelColorCvarName(model, cvar_name, sizeof(cvar_name)))
        return true;    // auto-palette only

    cvar_t *v = Cvar_FindVar(cvar_name);
    if (!v || !v->string || !v->string[0])
        return true;    // auto-palette only

    color_t parsed;
    if (!VI_ParseColor(v->string, &parsed))
        return true;    // unparseable override ignored — auto-palette

    *out_color = parsed;
    if (has_override) *has_override = true;
    return true;
}

/* Set an override color. `color_str` may be "#RRGGBB" form or any form
 * `VI_ParseColor` accepts. Empty string clears the override.
 * On creation, the cvar is registered with
 * `CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL`; existing config-loaded cvars
 * are upgraded by re-calling Cvar_Get with the flags (engine OR's them in).
 *
 * `from` threads through to `Cvar_Set_From` so FROM_MENU / FROM_CONSOLE
 * dirty-marking reaches `Q2PROX_MarkDirtyScope` and routes to the correct
 * local target (mod-local outside demo, demo_visual during playback). */
void VI_SetPlayerModelColor(const char *model, const char *color_str, from_t from)
{
    char cvar_name[MAX_QPATH];
    if (!VI_PlayerModelColorCvarName(model, cvar_name, sizeof(cvar_name)))
        return;

    // Upgrade-or-create with the local Q2PRO-X flags. If a config `set`
    // line was previously loaded into a custom cvar, this Cvar_Get call
    // OR's in the flags on the existing cvar (engine behavior) without
    // wiping the value.
    cvar_t *v = Cvar_Get(cvar_name, "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    if (!v)
        return;

    Cvar_SetByVar(v, color_str ? color_str : "", from);
}

void VI_ResetPlayerModelColor(const char *model, from_t from)
{
    VI_SetPlayerModelColor(model, "", from);
}

bool VI_ShouldHighlightPlayer(int entnum)
{
    if (PA_Color(entnum - 1, NULL)) return true;
    if (cl_esports_mode == ESPORTS_MAXIMUM || !cl_vis_enable || !cl_vis_enable->integer)
        return false;
    if (!cl_vis_players || !cl_vis_players->integer)
        return false;
    if (cl.maxclients <= 1 && (!cl_vis_singleplayer || !cl_vis_singleplayer->integer))
        return false;

    int mode = cl_vis_players_mode ? cl_vis_players_mode->integer : 0;
    if (mode <= 0)
        return false;

    // Self suppression.
    if (entnum == cl.frame.clientNum + 1) {
        if (!cl_vis_players_self || !cl_vis_players_self->integer)
            return false;
    }

    return true;
}

static const char *VI_PlayerModelNameForEnt(int entnum)
{
    if (entnum <= 0 || entnum >= MAX_EDICTS)
        return NULL;

    const centity_t *cent = &cl_entities[entnum];
    const centity_state_t *state = &cent->current;
    if (cent->serverframe != cl.frame.number || state->number != entnum ||
        (state->modelindex != MODELINDEX_PLAYER && state->modelindex2 != MODELINDEX_PLAYER))
        return NULL;

    /* A body-queue copy keeps the skin slot but gets a new entity number.
     * Match the model, overrides and fallback used by CL_AddPacketEntities. */
    extern const clientinfo_t *MSO_EffectiveClientinfo(const centity_state_t *);
    const clientinfo_t *ci = MSO_EffectiveClientinfo(state);
    if (!ci->skin || !ci->model)
        ci = &cl.baseclientinfo;
    return ci->model_name[0] ? ci->model_name : NULL;
}

static int VI_PlayerPartModelIndex(const char *model)
{
    if (!model || !*model)
        return -1;
    for (int i = 0; i < VIS_PLAYER_PART_MODEL_COUNT; i++)
        if (!Q_stricmp(model, s_vis_player_part_model_names[i]))
            return i;
    return -1;
}

static bool VI_IsGlobalPlayerPartColorString(const char *str)
{
    return !str || !str[0]
        || !Q_stricmp(str, "global")
        || !Q_stricmp(str, "auto")
        || !Q_stricmp(str, "default");
}

static bool VI_GetExplicitPlayerPartColor(int entnum, int part, color_t *out)
{
    if (!cl_vis_player_parts_source || cl_vis_player_parts_source->integer != 3)
        return false;

    const char *model = VI_PlayerModelNameForEnt(entnum);
    int mi = VI_PlayerPartModelIndex(model);
    if (mi < 0 || part < 0 || part >= VIS_PLAYER_PART_COUNT)
        return false;

    cvar_t *v = cl_vis_player_parts_model_color[mi][part];
    if (!v || VI_IsGlobalPlayerPartColorString(v->string))
        return false;

    color_t parsed;
    parsed.u32 = MakeColor(255, 255, 255, 255);
    if (!VI_ParseColor(v->string, &parsed))
        return false;

    *out = parsed;
    return true;
}

static void VI_GetPlayerPartColor(int entnum, int part, cvar_t *global_cvar, color_t *out)
{
    out->u32 = MakeColor(255, 255, 255, 255);
    if (global_cvar && global_cvar->string[0])
        VI_ParseColor(global_cvar->string, out);

    VI_GetExplicitPlayerPartColor(entnum, part, out);
}

static void VI_ScaleColorRGB(color_t *color, float scale)
{
    scale = Q_clipf(scale, 0.0f, 10.0f);
    color->u8[0] = (byte)Q_clipf(color->u8[0] * scale, 0.0f, 255.0f);
    color->u8[1] = (byte)Q_clipf(color->u8[1] * scale, 0.0f, 255.0f);
    color->u8[2] = (byte)Q_clipf(color->u8[2] * scale, 0.0f, 255.0f);
}

/* A named colour is a complete, explicit player tint. Submit once through the
 * existing tint renderer, before general highlight modes (including parts).
 * It retains depth testing and the original pose; no shader/geometry variant. */
static bool VI_AddNamedPlayerTint(const entity_t *original, int entnum, bloom_category_t category)
{
    color_t color;
    if (!original->model || !PA_Color(entnum - 1, &color)) return false;
    entity_t tint = *original;
    tint.bloom_category = category;
    tint.q2prox_contact_entnum = 0;
    tint.flags = (tint.flags & ~(RF_VIS_SHELL | RF_VIS_COMBINED | RF_VIS_PART_TINT
                  | RF_VIS_EMIT_COMBINED | RF_SHELL_MASK))
                  | RF_TRANSLUCENT | RF_ENTITY_COLOR | RF_VIS_TINT;
    tint.rgba = color;
    tint.alpha = 0.65f;
    tint.vis_bloom_gain = 1.0f;
    V_AddEntity(&tint);
    return true;
}

void VI_AddPlayerHighlight(const entity_t *original, int entnum)
{
    if (VI_AddNamedPlayerTint(original, entnum, BLOOM_PLAYERS)) return;
    entity_t bloom_original = *original;
    bloom_original.bloom_category = BLOOM_PLAYERS;
    original = &bloom_original;
    /* Q2PRO-X 2026-04-26 perf: count player highlight invocations so
     * `vis_perf` can show whether the player path or the item path is
     * the dominant cost. */
    s_vi_perf_cur.player_drawn++;
    int mode = cl_vis_players_mode ? cl_vis_players_mode->integer : 1;
    int style = cl_vis_players_style ? cl_vis_players_style->integer : VIS_STYLE_SHELL_TINT;
    float brightness = cl_vis_players_brightness ? Q_clipf(cl_vis_players_brightness->value, 0.0f, 10.0f) : 1.0f;

    if (brightness <= 0.0f)
        return;

    // Resolve effective mode.
    int effective_mode = mode;
    if (mode == VIS_PLAYER_MODE_AUTO) {
        // auto: team first, duel second, else fallback.
        if (s_team.committed)
            effective_mode = VIS_PLAYER_MODE_TEAM;
        else if (s_duel.committed)
            effective_mode = VIS_PLAYER_MODE_DUEL;
        else
            effective_mode = cl_vis_players_auto_fallback ? Q_clip(cl_vis_players_auto_fallback->integer,
                                                                   VIS_PLAYER_MODE_ALL, VIS_PLAYER_MODE_FFA) : VIS_PLAYER_MODE_FFA;
    }

    // Explicit duel mode: if not committed, fall back to all.
    if (mode == VIS_PLAYER_MODE_DUEL && !s_duel.committed)
        effective_mode = VIS_PLAYER_MODE_ALL;

    // Explicit team mode: if not committed, fall back.
    if (mode == VIS_PLAYER_MODE_TEAM && !s_team.committed) {
        int fb = cl_vis_players_team_fallback ? Q_clip(cl_vis_players_team_fallback->integer,
                                                       VIS_PLAYER_MODE_ALL, VIS_PLAYER_MODE_DUEL) : VIS_PLAYER_MODE_DUEL;
        effective_mode = fb;
        // If fallback is duel and duel not committed, cascade to all.
        if (effective_mode == VIS_PLAYER_MODE_DUEL && !s_duel.committed)
            effective_mode = VIS_PLAYER_MODE_ALL;
    }

    // Determine color.
    color_t color;
    if (effective_mode == VIS_PLAYER_MODE_TEAM) {
        // Team: use friendly/enemy colors.
        if (!VI_GetTeamColor(entnum, &color))
            return;  // unknown team — skip
    } else if (effective_mode == VIS_PLAYER_MODE_DUEL) {
        // Duel: use duel pair colors.
        if (!VI_GetDuelColor(entnum, &color))
            return;  // not in the duel pair — skip
    } else if (effective_mode == VIS_PLAYER_MODE_FFA) {
        // random_ffa: stable color from palette based on client slot.
        int slot = (entnum - 1) & 0xff;
        color = s_ffa_palette[slot % FFA_PALETTE_SIZE];
    } else if (effective_mode == VIS_PLAYER_MODE_MODEL
            || effective_mode == VIS_PLAYER_MODE_MODEL_PARTS) {
        // model: color by resolved player-model directory name. Does NOT
        // require team/duel commit state — this is the mode purpose-built
        // for demo watching where friendly/enemy truth isn't meaningful.
        int slot = (entnum - 1) & 0xff;
        const char *mname = VI_PlayerModelNameForEnt(entnum);
        if (mname && *mname) {
            // Resolved model name — explicit override wins, else the
            // deterministic FNV hash palette from vi_model_auto_color.
            VI_GetPlayerModelColor(mname, &color, NULL);
        } else {
            // No resolvable model name (before configstrings arrive,
            // or rare entity with cleared clientinfo). Slot FFA palette
            // keeps the mode's "every visible player gets a colour"
            // promise without ever returning palette[0] for everyone.
            color = s_ffa_palette[slot % FFA_PALETTE_SIZE];
        }
    } else {
        // all: use configured player color.
        color.u32 = MakeColor(102, 255, 255, 255);
        if (cl_vis_players_color)
            VI_ParseColor(cl_vis_players_color->string, &color);
    }

    float base_gain = Q_clipf(brightness, 0.0f, 1.0f);
    float emit_alpha = Q_clipf((brightness - 1.0f) / 4.0f, 0.0f, 1.0f);

    color_t base_color = color;
    if (base_gain < 1.0f) {
        base_color.u8[0] = (byte)(color.u8[0] * base_gain);
        base_color.u8[1] = (byte)(color.u8[1] * base_gain);
        base_color.u8[2] = (byte)(color.u8[2] * base_gain);
    }

    bool part_tint_active = original->model && effective_mode == VIS_PLAYER_MODE_MODEL_PARTS;
    if (part_tint_active && cl_vis_player_parts_no_shell && cl_vis_player_parts_no_shell->integer) {
        if (style == VIS_STYLE_SHELL)
            style = 0;
        else if (style == VIS_STYLE_SHELL_TINT)
            style = VIS_STYLE_TINT;
    }
    bool part_replace_tint = part_tint_active
                          && (!cl_vis_player_parts_replace_tint
                           || cl_vis_player_parts_replace_tint->integer);
    float part_alpha = cl_vis_player_parts_alpha ? Q_clipf(cl_vis_player_parts_alpha->value, 0.0f, 1.0f) : 0.35f;
    float part_color_gain = cl_vis_player_parts_brightness ? Q_clipf(cl_vis_player_parts_brightness->value, 0.0f, 10.0f) : 1.0f;

    /* TZ 2026-06-01 Phase A — player part-tint overlay (one extra pass per
     * player).  Manual per-part colours + procedural classifier on the MD2/MD3
     * body.  With replace-tint enabled (default), this pass replaces the legacy
     * flat whole-player tint below. The separate no-shell option suppresses
     * both ordinary and additive outlines without disabling part colours. */
    if (part_tint_active) {
        entity_t part = *original;
        part.vis_bloom_gain = brightness * part_color_gain;
        part.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
        part.flags = (part.flags & ~(RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_COMBINED
                     | RF_VIS_EMIT_COMBINED | RF_SHELL_MASK))
                     | RF_TRANSLUCENT | RF_ENTITY_COLOR | RF_VIS_PART_TINT;
        part.rgba  = base_color;   /* MD5 / non-gpu-lerp fallback = flat tint */
        part.alpha = part_alpha * base_gain;
        cvar_t *pcv[5] = {
            cl_vis_player_parts_head_color,  cl_vis_player_parts_arms_color,
            cl_vis_player_parts_torso_color, cl_vis_player_parts_legs_color,
            cl_vis_player_parts_weapon_color
        };
        for (int pi = 0; pi < 5; pi++) {
            color_t pcol;
            VI_GetPlayerPartColor(entnum, pi, pcv[pi], &pcol);
            VI_ScaleColorRGB(&pcol, part_color_gain);
            part.vis_part_color[pi] = pcol;
        }
        uint8_t pbits = 0;
        if (cl_vis_player_parts_fullbright && cl_vis_player_parts_fullbright->integer) pbits |= 1u;
        if (!cl_vis_player_parts_head   || cl_vis_player_parts_head->integer)   pbits |= (1u << 1);
        if (!cl_vis_player_parts_arms   || cl_vis_player_parts_arms->integer)   pbits |= (1u << 2);
        if (!cl_vis_player_parts_torso  || cl_vis_player_parts_torso->integer)  pbits |= (1u << 3);
        if (!cl_vis_player_parts_legs   || cl_vis_player_parts_legs->integer)   pbits |= (1u << 4);
        if (!cl_vis_player_parts_weapon || cl_vis_player_parts_weapon->integer) pbits |= (1u << 5);
        if (cl_vis_player_parts_debug && COM_DEVELOPER)
            pbits |= (uint8_t)((cl_vis_player_parts_debug->integer & 3) << 6);
        part.vis_part_bits      = pbits;
        part.vis_part_alpha     = part.alpha;
        part.vis_part_mask_mode = (uint8_t)(cl_vis_player_parts_mask_mode ? cl_vis_player_parts_mask_mode->integer : 1);
        part.vis_part_legs_end      = cl_vis_player_parts_legs_end      ? cl_vis_player_parts_legs_end->value      : 0.43f;
        part.vis_part_head_start    = cl_vis_player_parts_head_start    ? cl_vis_player_parts_head_start->value    : 0.86f;
        part.vis_part_softness      = cl_vis_player_parts_softness      ? cl_vis_player_parts_softness->value      : 0.035f;
        part.vis_part_arms_z_min    = cl_vis_player_parts_arms_z_min    ? cl_vis_player_parts_arms_z_min->value    : 0.38f;
        part.vis_part_arms_z_max    = cl_vis_player_parts_arms_z_max    ? cl_vis_player_parts_arms_z_max->value    : 0.78f;
        part.vis_part_arms_side     = cl_vis_player_parts_arms_side     ? cl_vis_player_parts_arms_side->value     : 0.58f;
        part.vis_part_arms_softness = cl_vis_player_parts_arms_softness ? cl_vis_player_parts_arms_softness->value : 0.12f;
        /* Fill alpha does not own the independent bloom attachment. */
        V_AddEntity(&part);
    }

    float sscale = cl_vis_players_shell_scale ? Q_clipf(cl_vis_players_shell_scale->value, 0.0f, 0.05f) : 0.02f;

    #define SET_SHELL_BITS_P(ent, c) do { \
        if ((c).u8[0] >= (c).u8[1] && (c).u8[0] >= (c).u8[2]) \
            (ent).flags |= RF_SHELL_RED; \
        else if ((c).u8[1] >= (c).u8[2]) \
            (ent).flags |= RF_SHELL_GREEN; \
        else \
            (ent).flags |= RF_SHELL_BLUE; \
    } while(0)

    /* Pre-compute alphas — used by both legacy and combined paths. */
    float shell_alpha = cl_vis_players_shell_alpha
                        ? Q_clipf(cl_vis_players_shell_alpha->value, 0.05f, 0.95f)
                        : 0.28f;
    float tint_alpha  = cl_vis_players_alpha
                        ? Q_clipf(cl_vis_players_alpha->value, 0.05f, 0.95f)
                        : 0.20f;

    /* Q2PRO-X 2026-04-26 perf: combined-entity path for player
     * shell+tint, parallel to the items path.  Player count is bounded
     * (≤ 32) so the savings are smaller than for items but the code
     * paths stay symmetric. */
    if (style == VIS_STYLE_SHELL_TINT) {
        if (part_replace_tint) {
            entity_t shell = *original;
            shell.vis_bloom_gain = brightness;
            shell.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            shell.flags = RF_TRANSLUCENT | RF_VIS_SHELL;
            shell.rgba = base_color;
            SET_SHELL_BITS_P(shell, base_color);
            shell.vis_shell_scale = sscale;
            shell.alpha = shell_alpha;
            V_AddEntity(&shell);
        } else {
            entity_t combined = *original;
            combined.vis_bloom_gain = brightness;
            combined.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            combined.flags = RF_TRANSLUCENT | RF_VIS_COMBINED;
            combined.rgba = base_color;
            SET_SHELL_BITS_P(combined, base_color);
            combined.vis_shell_scale = sscale;
            combined.vis_shell_alpha = shell_alpha;
            combined.vis_tint_rgba   = base_color;
            combined.vis_tint_alpha  = tint_alpha;
            combined.alpha           = shell_alpha;
            V_AddEntity(&combined);
        }
    } else if (style == VIS_STYLE_SHELL) {
        entity_t shell = *original;
        shell.vis_bloom_gain = brightness;
        shell.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
        shell.flags = RF_TRANSLUCENT | RF_VIS_SHELL;
        shell.rgba = base_color;
        SET_SHELL_BITS_P(shell, base_color);
        shell.vis_shell_scale = sscale;
        shell.alpha = shell_alpha;
        V_AddEntity(&shell);
    } else if (style == VIS_STYLE_TINT && !part_replace_tint) {
        entity_t tint = *original;
        tint.vis_bloom_gain = brightness;
        tint.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
        tint.flags = RF_TRANSLUCENT | RF_ENTITY_COLOR | RF_VIS_TINT;
        tint.rgba = base_color;
        tint.alpha = tint_alpha;
        V_AddEntity(&tint);
    }

    /* Additive emit passes — separate submissions like items above. */
    if (emit_alpha > 0.01f) {
        if (style == VIS_STYLE_SHELL || style == VIS_STYLE_SHELL_TINT) {
            entity_t emit = *original;
            emit.vis_bloom_gain = brightness;
            emit.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            emit.flags = RF_VIS_ADDITIVE | RF_VIS_SHELL;
            emit.rgba = color;
            SET_SHELL_BITS_P(emit, color);
            emit.vis_shell_scale = sscale;
            emit.alpha = emit_alpha;
            V_AddEntity(&emit);
        }
        if (!part_replace_tint && (style == VIS_STYLE_TINT || style == VIS_STYLE_SHELL_TINT)) {
            entity_t emit = *original;
            emit.vis_bloom_gain = brightness;
            emit.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
            emit.flags = RF_VIS_ADDITIVE | RF_ENTITY_COLOR | RF_VIS_TINT;
            emit.rgba = color;
            emit.alpha = Q_clipf(emit_alpha * 0.35f, 0.0f, 0.8f);
            V_AddEntity(&emit);
        }
    }

    #undef SET_SHELL_BITS_P
}

void VI_AddPlayerWeaponPartHighlight(const entity_t *original, int entnum, int weapon_index)
{
    if (original && VI_AddNamedPlayerTint(original, entnum, BLOOM_PLAYER_WEAPON)) return;
    if (!original || !original->model || !VI_PlayerPartModeActive())
        return;

    float brightness = cl_vis_players_brightness ? Q_clipf(cl_vis_players_brightness->value, 0.0f, 10.0f) : 1.0f;
    float base_gain = Q_clipf(brightness, 0.0f, 1.0f);
    float part_alpha = cl_vis_player_parts_alpha ? Q_clipf(cl_vis_player_parts_alpha->value, 0.0f, 1.0f) : 0.35f;
    float effective_alpha = part_alpha * base_gain;
    if (base_gain <= 0.0f)
        return;

    color_t weapon_color;
    bool custom = cl_vis_player_parts_weapon_source
               && cl_vis_player_parts_weapon_source->integer == 1;

    if (!custom && VI_GetExplicitPlayerPartColor(entnum, VIS_PLAYER_PART_WEAPON,
                                                &weapon_color)) {
        // Explicit per-model weapon colour overrides the shared weapon palette.
    } else if (!custom) {
        vis_item_class_t cls = VI_ClassifyPlayerWeaponIndex(weapon_index);
        if (cls <= VI_NONE || !VI_GetItemClassColor(cls, &weapon_color))
            custom = true;
    }

    if (custom)
        VI_GetPlayerPartColor(entnum, VIS_PLAYER_PART_WEAPON,
                              cl_vis_player_parts_weapon_color, &weapon_color);

    float part_color_gain = cl_vis_player_parts_brightness ? Q_clipf(cl_vis_player_parts_brightness->value, 0.0f, 10.0f) : 1.0f;
    VI_ScaleColorRGB(&weapon_color, part_color_gain);

    entity_t tint = *original;
    tint.bloom_category = BLOOM_PLAYER_WEAPON;

    tint.q2prox_contact_entnum = 0;   /* a highlight copy never owns wounds */
    tint.flags = (tint.flags & ~(RF_VIS_SHELL | RF_VIS_COMBINED
               | RF_VIS_EMIT_COMBINED | RF_SHELL_MASK))
               | RF_TRANSLUCENT | RF_ENTITY_COLOR | RF_VIS_TINT;
    // A held weapon is a separate, uniformly tinted mesh. Share the
    // fullbright setting without assigning body-part weights to it.
    tint.vis_part_bits = cl_vis_player_parts_fullbright && cl_vis_player_parts_fullbright->integer ? 1u : 0u;
    tint.rgba = weapon_color;
    tint.alpha = effective_alpha;
    tint.vis_bloom_gain = brightness * part_color_gain;
    V_AddEntity(&tint);
}

/* =========================================================================
 * Player model color — console commands + palette preset table
 *
 * Preset palette is the same menu-facing set used by the C-built
 * `q2prox_vis_player_model_colors` editor. Users can pass preset names
 * to `cl_vis_player_model_color` instead of raw `#RRGGBB` values.
 * ========================================================================= */

typedef struct {
    const char *name;     // short preset name
    const char *value;    // "#RRGGBB"
} vi_model_preset_t;

/* Extended palette for model-color overrides. Ordered so cycling
 * feels natural (spectrum: cyan→blue→green→yellow→orange→red→magenta→
 * purple→gray scale). Each primary colour has a light and dark variant
 * so users can pick matching tones for a group of models. */
static const vi_model_preset_t vi_model_presets[] = {
    /* Q2PRO-X 2026-04-27: capitalised display names. The lookup at
     * VI_PlayerModelPresetIndexByValue() compares hex values, and
     * VI_PlayerModelColor_f() compares the user argument with
     * Q_stricmp (case-insensitive), so `cyan`, `Cyan`, `CYAN` all
     * still match. The cvar storage holds the hex value, never the
     * preset name. */
    /* Named RGB primaries/secondaries are exact, fully saturated colours.
     * Pastel/dark variants have their own names below. Raw user HEX/RGB
     * values remain literal; do not remap them through this palette. */
    { "Cyan",      "#00ffff" },
    { "Sky",       "#99ddff" },
    { "Teal",      "#2288aa" },
    { "Blue",      "#0000ff" },
    { "Navy",      "#1133aa" },
    { "Green",     "#00ff00" },
    { "Lime",      "#66ff66" },
    { "Forest",    "#228822" },
    { "Yellow",    "#ffff00" },
    { "Pale",      "#ffff99" },
    { "Gold",      "#ccaa22" },
    { "Orange",    "#ff6633" },
    { "Peach",     "#ffaa77" },
    { "Burnt",     "#cc5522" },
    { "Red",       "#ff0000" },
    { "Pink",      "#ff99aa" },
    { "Crimson",   "#aa1133" },
    { "Magenta",   "#ff00ff" },
    { "Hotpink",   "#ff99dd" },
    { "Purple",    "#9933cc" },
    { "White",     "#ffffff" },
    { "Lightgray", "#cccccc" },
    { "Gray",      "#888888" },
    { "Darkgray",  "#444444" },
    { "Black",     "#000000" },
    { "Light grey", "#d0d0d0" },
    { "Grey", "#808080" },
    { "Dark grey", "#303030" },
    { "Dark red", "#800020" },
    { "Fire red", "#ff3300" },
    { "Cream", "#fff0c0" },
    { "Dark green", "#006633" },
    { "Mint", "#66ffbb" },
    { "Turquoise", "#20b2aa" },
    { "Azure", "#3399ff" },
    { "Indigo", "#4b0082" },
    { "Violet", "#9933ff" },
    { "Lilac", "#c8a2c8" },
    { "Brown", "#8b4513" },
    { "Beige", "#d2b48c" },
    { "Graphite", "#606060" },
    { "Silver", "#a0a0a0" },
    { "Light", "#e7edf2" },
    { "Dark", "#1f1f1f" },
    { "Ochre", "#cc9933" },
    { "Brick", "#993333" },
    { "Warm gold", "#ffcc00" },
    { "Yellow green", "#99cc33" },
    { "Light green", "#8fe38b" },
    { "Electric cyan", "#10ccff" },
    { "Deep violet", "#af00ff" },
    { "Bright mint", "#00ff66" },
    { "Aqua", "#66ffff" },
};

#define VI_MODEL_PRESET_COUNT   q_countof(vi_model_presets)

const char *VI_PlayerModelPresetValueByIndex(int idx)
{
    if (idx < 0 || idx >= (int)VI_MODEL_PRESET_COUNT)
        return NULL;
    return vi_model_presets[idx].value;
}

const char *VI_PlayerModelPresetNameByIndex(int idx)
{
    if (idx < 0 || idx >= (int)VI_MODEL_PRESET_COUNT)
        return NULL;
    return vi_model_presets[idx].name;
}

int VI_PlayerModelPresetCount(void)
{
    return (int)VI_MODEL_PRESET_COUNT;
}

/* Return preset index for a given "#RRGGBB" hex value (case-insensitive,
 * accepts both "#rrggbb" and "rrggbb"). Returns -1 if not in palette. */
int VI_PlayerModelPresetIndexByValue(const char *hex)
{
    if (!hex || !*hex)
        return -1;
    if (*hex == '#') hex++;
    for (int i = 0; i < (int)VI_MODEL_PRESET_COUNT; i++) {
        const char *pv = vi_model_presets[i].value;
        if (*pv == '#') pv++;
        if (!Q_stricmp(hex, pv))
            return i;
    }
    return -1;
}

/* `cl_vis_player_model_color <model> <#RRGGBB|preset|reset>` */
static void VI_PlayerModelColor_f(void)
{
    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s <model> <#RRGGBB|preset-name|reset>\n",
                   Cmd_Argv(0));
        Com_Printf("Preset names:");
        for (int i = 0; i < (int)VI_MODEL_PRESET_COUNT; i++)
            Com_Printf(" %s", vi_model_presets[i].name);
        Com_Printf("\nReset: clears the override, model falls back to "
                   "automatic palette color.\n");
        return;
    }

    const char *model = Cmd_Argv(1);
    const char *arg   = Cmd_Argv(2);

    char cvar_name[MAX_QPATH];
    if (!VI_PlayerModelColorCvarName(model, cvar_name, sizeof(cvar_name))) {
        Com_Printf("Invalid model name \"%s\".\n", model);
        return;
    }

    if (!Q_stricmp(arg, "reset") || !Q_stricmp(arg, "clear") ||
        !Q_stricmp(arg, "auto")  || !Q_stricmp(arg, "default")) {
        VI_ResetPlayerModelColor(model, FROM_CONSOLE);
        Com_Printf("Player model \"%s\" color reset to automatic "
                   "(cvar \"%s\" cleared).\n", model, cvar_name);
        return;
    }

    // Accept a preset name too.
    for (int i = 0; i < (int)VI_MODEL_PRESET_COUNT; i++) {
        if (!Q_stricmp(arg, vi_model_presets[i].name)) {
            VI_SetPlayerModelColor(model, vi_model_presets[i].value, FROM_CONSOLE);
            Com_Printf("Player model \"%s\" color set to %s (%s).\n",
                       model, vi_model_presets[i].name,
                       vi_model_presets[i].value);
            return;
        }
    }

    // Otherwise treat as raw #RRGGBB / RRGGBB. VI_ParseColor accepts both.
    color_t parsed;
    if (!VI_ParseColor(arg, &parsed)) {
        Com_Printf("Invalid color \"%s\". Use #RRGGBB, a preset name, "
                   "or `reset`.\n", arg);
        return;
    }
    VI_SetPlayerModelColor(model, arg, FROM_CONSOLE);
    Com_Printf("Player model \"%s\" color set to %s.\n", model, arg);
}

/*
===============
VI_UpgradeLoadedModelColorCvars

Config-loaded `set cl_vis_player_model_color_<model> "#..."` lines
create a weak CVAR_CUSTOM cvar at load time. Without Q2PROXCFG_LOCAL
flags these cvars are INVISIBLE to both `Cvar_WriteQ2proxVariables`
(skipped by the `!(var->flags & scope_mask)` gate) — so a subsequent
autosave writes the mod-local / demo-visual cfg WITHOUT these
entries, silently dropping overrides the user configured on disk
but never touched via the menu.

This upgrader walks `cvar_vars`, matches the dynamic prefix, and
re-calls `Cvar_Get(name, "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)`
— which OR's the flags onto the existing cvar (engine behaviour)
without wiping the loaded value. Idempotent: already-upgraded cvars
are a no-op (flags already present). Does NOT create cvars on miss.

Called from:
  - VI_Init (once, after the base/mod cfg has been loaded)
  - every vis_items.c console command that lists, sets, or resets
    model colors (so a user never interacts with stale flags)
  - the menu Push in `src/client/ui/vis_player_models.c` (so the
    editor sees true override state)
  - write-side: the Q2PROX_WriteLocalConfig /
    Q2PROX_WriteDemoVisualConfig paths in `src/client/main.c` call
    this BEFORE writing, so on-disk overrides survive any autosave
    that might run before the user ever touches the menu.
===============
*/
void VI_UpgradeLoadedModelColorCvars(void)
{
    size_t prefix_len = strlen(VIS_PLAYER_MODEL_COLOR_PREFIX);
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (Q_strncasecmp(v->name, VIS_PLAYER_MODEL_COLOR_PREFIX,
                          prefix_len) != 0)
            continue;
        if (v->flags & CVAR_Q2PROXCFG_LOCAL)
            continue;   // already upgraded
        // Cvar_Get with an existing cvar preserves its string and
        // OR's in the new flags. Safe even if the cvar was loaded
        // with CVAR_USER_CREATED — flag OR is additive.
        Cvar_Get(v->name, "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    }
}

/*
===============
VI_ClearDemoCreatedModelColorCvars

Called by Q2PROX_DemoVisualLeave AFTER the generic CVAR_Q2PROXCFG_LOCAL
snapshot has been restored, and BEFORE the snapshot is freed. Used to
clean up dynamic prefix cvars that were CREATED by the demo_visual cfg
apply (i.e. not present before the demo) — those aren't in the
snapshot, so the generic restore leaves them at their demo values.

Without this cleanup, a demo-only `set cl_vis_player_model_color_newmodel
"#..."` would leave `newmodel` with the demo's color live after demo
end → next autosave of mod-local cfg (or of the next demo-visual
session) would pick it up.

Caller passes a predicate that answers "was this cvar name in the
pre-demo snapshot?" so vis_items.c doesn't need to know the snapshot
data structure. Any prefix cvar NOT in the snapshot gets its string
cleared to "" via FROM_CODE — functionally equivalent to the cvar
not existing (no override, auto palette fallback). The empty-string
write filter in Cvar_WriteQ2proxVariables then keeps these cleared
entries out of mod-local / demo-visual cfgs.
===============
*/
void VI_ClearDemoCreatedModelColorCvars(
    bool (*was_in_snapshot)(const char *name, void *ctx),
    void *ctx)
{
    if (!was_in_snapshot)
        return;

    size_t prefix_len = strlen(VIS_PLAYER_MODEL_COLOR_PREFIX);
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (Q_strncasecmp(v->name, VIS_PLAYER_MODEL_COLOR_PREFIX,
                          prefix_len) != 0)
            continue;
        if (was_in_snapshot(v->name, ctx))
            continue;   // existed pre-demo → generic restore already fixed it
        if (!v->string || !v->string[0])
            continue;   // already empty, nothing to do
        // Demo-created with a non-empty string — clear it. FROM_CODE
        // so we don't dirty any scope (this is a restore, not a user
        // action).
        Cvar_SetByVar(v, "", FROM_CODE);
    }
}

/* `cl_vis_player_models_info` — print every installed model with its
 * effective color + override status, and any prefix cvars whose
 * sanitized suffix does NOT match an installed model (true orphans:
 * overrides loaded from a mod that isn't currently mounted). */
static void VI_PlayerModelsInfo_f(void)
{
    // Heal any loaded-but-not-upgraded prefix cvars so the live
    // `has_override` lookup below reflects their real contribution.
    VI_UpgradeLoadedModelColorCvars();

    // Enumerate models via filesystem (independent of UI state so the
    // command works in the dedicated-server build and before UI init).
    char **dirnames;
    int ndirs = 0;
    dirnames = (char **)FS_ListFiles("players", NULL, FS_SEARCH_DIRSONLY, &ndirs);

    Com_Printf("--- Player model colors ---\n");
    Com_Printf("  %-20s %-10s %s\n", "model", "color", "source");

    // Build a list of sanitized suffixes for installed models so we
    // can accurately detect orphan cvars below. Use UI_Malloc-style
    // heap array; cheap — typical install has 1..20 models.
    #define MAX_INSTALLED_MODELS 256
    char installed_suffixes[MAX_INSTALLED_MODELS][MAX_QPATH];
    int  n_installed = 0;

    int printed = 0;
    if (dirnames) {
        for (int i = 0; i < ndirs; i++) {
            char scratch[MAX_QPATH];
            Q_concat(scratch, sizeof(scratch), "players/", dirnames[i], "/tris.md2");
            if (!FS_FileExists(scratch))
                continue;

            color_t eff;
            bool has_override = false;
            VI_GetPlayerModelColor(dirnames[i], &eff, &has_override);
            Com_Printf("  %-20s #%02x%02x%02x   %s\n",
                       dirnames[i],
                       eff.u8[0], eff.u8[1], eff.u8[2],
                       has_override ? "override" : "auto");
            printed++;

            if (n_installed < MAX_INSTALLED_MODELS) {
                vi_sanitize_model_name(dirnames[i],
                                       installed_suffixes[n_installed],
                                       sizeof(installed_suffixes[n_installed]));
                n_installed++;
            }
        }
        FS_FreeList((void **)dirnames);
    }

    if (!printed)
        Com_Printf("  (no player models found in current search path)\n");

    // True orphans: prefix cvar whose sanitized suffix doesn't match
    // any installed model we just printed.
    size_t prefix_len = strlen(VIS_PLAYER_MODEL_COLOR_PREFIX);
    int orphan = 0;
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (Q_strncasecmp(v->name, VIS_PLAYER_MODEL_COLOR_PREFIX,
                          prefix_len) != 0)
            continue;
        if (!v->string || !v->string[0])
            continue;
        const char *suffix = v->name + prefix_len;
        bool matches_installed = false;
        for (int i = 0; i < n_installed; i++) {
            if (Q_stricmp(suffix, installed_suffixes[i]) == 0) {
                matches_installed = true;
                break;
            }
        }
        if (matches_installed)
            continue;
        if (!orphan)
            Com_Printf("--- Orphaned overrides (no matching player model in path) ---\n");
        Com_Printf("  %s = %s\n", v->name, v->string);
        orphan++;
    }
    #undef MAX_INSTALLED_MODELS
}

/* `cl_vis_player_model_colors_reset` — clear every currently-registered
 * dynamic model-color cvar to empty (falls back to auto palette for all
 * models). Emits FROM_CONSOLE so the Q2PRO-X dirty tracker flushes. */
static void VI_PlayerModelColorsReset_f(void)
{
    // Upgrade any cfg-loaded weak cvars first so they actually get
    // cleared via the usual FROM_CONSOLE path. Without this, a
    // CVAR_CUSTOM cvar loaded from a previous session would have
    // its string cleared here but stay weak — and if the user ran
    // `cl_vis_player_model_colors_reset` expecting a clean config,
    // the cvar would still be invisible to Cvar_WriteQ2proxVariables.
    VI_UpgradeLoadedModelColorCvars();

    int cleared = 0;
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (!Q_strncasecmp(v->name, VIS_PLAYER_MODEL_COLOR_PREFIX,
                           strlen(VIS_PLAYER_MODEL_COLOR_PREFIX))) {
            if (v->string && v->string[0]) {
                Cvar_SetByVar(v, "", FROM_CONSOLE);
                cleared++;
            }
        }
    }
    Com_Printf("Cleared %d player-model color override(s). All models now "
               "use the automatic palette.\n", cleared);
}

void VI_ItemsInfo_f(void)
{
    static const char *style_names[] = { "off", "shell", "tint", "shell+tint" };

    Com_Printf("--- Item Visibility Info ---\n");
    Com_Printf("cl_vis_enable:       %d\n", cl_vis_enable ? cl_vis_enable->integer : 0);
    Com_Printf("cl_vis_singleplayer: %d\n", cl_vis_singleplayer ? cl_vis_singleplayer->integer : 0);
    Com_Printf("cl_vis_items:        %d\n", cl_vis_items ? cl_vis_items->integer : 0);
    int style = cl_vis_items_style ? Q_clip(cl_vis_items_style->integer, 0, 3) : 0;
    Com_Printf("cl_vis_items_style:  %d (%s)\n", style, style_names[style]);
    Com_Printf("Maxclients:          %d\n", cl.maxclients);
    Com_Printf("Active:              %s\n", VI_IsEnabled() ? "yes" : "no");

    Com_Printf("Classified models:\n");
    for (int i = 1; i < VI_COUNT; i++) {
        if (s_class_count[i] > 0)
            Com_Printf("  %-16s  %d model(s)  enabled=%d  color=%s\n",
                       s_class_names[i], s_class_count[i],
                       cl_vis_class_enable[i] ? cl_vis_class_enable[i]->integer : 0,
                       cl_vis_class_color[i] ? cl_vis_class_color[i]->string : "?");
    }
    Com_Printf("----------------------------\n");
}

/* ------------------------------------------------------------------
 * Q2PRO-X 2026-04-26 perf-debug.
 *
 * Public hook called once per CL_AddPacketEntities to roll the
 * current-frame counters into "last completed" + accumulator.
 *
 * `vis_perf`       — print last-frame snapshot + per-frame averages.
 * `vis_perf_reset` — clear the accumulator + frame count.
 * ------------------------------------------------------------------ */
void VI_FrameBegin(void)
{
    /* Roll current → last and add to accumulator. */
    s_vi_perf_last = s_vi_perf_cur;

    s_vi_perf_acc.items_classified           += s_vi_perf_cur.items_classified;
    s_vi_perf_acc.item_shell_drawn           += s_vi_perf_cur.item_shell_drawn;
    s_vi_perf_acc.item_tint_drawn            += s_vi_perf_cur.item_tint_drawn;
    s_vi_perf_acc.item_emit_drawn            += s_vi_perf_cur.item_emit_drawn;
    s_vi_perf_acc.item_emit_combined_entities += s_vi_perf_cur.item_emit_combined_entities;
    s_vi_perf_acc.player_drawn               += s_vi_perf_cur.player_drawn;
    s_vi_perf_frames++;

    /* Reset for the new frame. */
    memset(&s_vi_perf_cur, 0, sizeof(s_vi_perf_cur));
}

/* Refresh-side counters for the RF_VIS_COMBINED two-pass path.  Lives
 * in src/refresh/mesh.c; the client links against those globals. */
extern unsigned r_vis_combined_drawn;
extern unsigned r_vis_combined_fallback;

/* Q2PRO-X 2026-05-15 perf — RF_VIS_EMIT_COMBINED counters (mesh.c).
 * Prove that the brightness>1 additive pair is no longer two separate
 * entities on the accepted shell+tint legacy path: per-frame the
 * shell pass count and tint pass count should both equal the count of
 * combined entities drawn (each entity produces one PASS 3 + one
 * PASS 4). */
extern unsigned r_vis_emit_combined_drawn;
extern unsigned r_vis_emit_combined_shell_passes;
extern unsigned r_vis_emit_combined_tint_passes;
extern unsigned r_vis_emit_combined_fallback;

/* Q2PRO-X 2026-05-15 P2A perf — RF_VIS_FUSED_OVER counters (mesh.c).
 * Prove the 4-pass combined+emit_combined path collapses to 2 fused
 * passes per item when the guard set passes (cvar on, both alpha
 * sums <= 1). */
extern unsigned r_vis_fused_drawn;
extern unsigned r_vis_fused_shell_passes;
extern unsigned r_vis_fused_tint_passes;
extern unsigned r_vis_fused_skipped_alpha;
extern unsigned r_vis_fused_skipped_cvar;

/* Q2PRO-X 2026-04-26 perf-debug counters surfaced in vis_perf so PO
 * can split the overlay cost.  Live in mesh.c. */
extern unsigned r_vis_overlay_seen;
extern unsigned r_vis_overlay_culled;
extern unsigned r_vis_overlay_draw_calls;
extern unsigned r_vis_overlay_noop_skipped;

/* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.  Queue counters live
 * in client/view.c and refresh/main.c respectively. */
extern unsigned r_vis_overlay_overflow;       /* view.c */
extern unsigned r_vis_overlay_drained_legacy; /* main.c */

/* Q2PRO-X 2026-04-27 perf — Phase 3 of Option O.  Bucket builder /
 * instanced draw counters.  All live in refresh/main.c. */
extern unsigned r_vis_overlay_buckets_per_frame;     /* last-frame snapshot */
extern unsigned r_vis_overlay_instances_per_frame;   /* last-frame snapshot */
extern unsigned r_vis_overlay_max_bucket_size;       /* last-frame snapshot */
extern unsigned r_vis_overlay_singleton_buckets;     /* cumulative */
extern unsigned r_vis_overlay_culled_before_bucket;  /* cumulative */
extern unsigned r_vis_overlay_instanced_calls;       /* cumulative */
extern unsigned r_vis_overlay_fallback_draws;        /* cumulative */
extern unsigned r_vis_overlay_shader_compile_fail;   /* latched bool */

static void VI_PerfDump_f(void)
{
    Com_Printf("---- vis_items perf snapshot ----\n");
    Com_Printf("VI_IsEnabled:        %s\n", VI_IsEnabled() ? "yes" : "no");
    Com_Printf("Maxclients:          %d\n", cl.maxclients);
    Com_Printf("Demo visual:         %s\n", Q2PROX_DemoVisualActive() ? "yes" : "no");
    /* Q2PRO-X 2026-04-27 v9.4 — surface the three diagnostic cvars
     * that gate overlay rendering behaviour.  Without these visible,
     * the "bloom missing on legacy overlay" investigation chased a
     * shader/MRT mystery for hours when the actual cause was a
     * stale gl_vis_overlay_lite=31 in q2pro-x.cfg stripping bloom
     * via bit 2.  Caught immediately if vis_perf shows it. */
    {
        cvar_t *batch = Cvar_FindVar("cl_vis_overlay_batch");
        cvar_t *lite  = Cvar_FindVar("gl_vis_overlay_lite");
        cvar_t *dbg   = Cvar_FindVar("r_vis_overlay_debug_mode");
        Com_Printf("cl_vis_overlay_batch:      %d %s\n",
                   batch ? batch->integer : 0,
                   batch && batch->integer ? "(Phase 3 instanced)" : "(Phase 2 / legacy)");
        Com_Printf("gl_vis_overlay_lite:      %d%s\n",
                   lite ? lite->integer : 0,
                   lite && lite->integer ? "  WARNING — diagnostic strip bits active" : "");
        Com_Printf("r_vis_overlay_debug_mode: %d%s\n",
                   dbg ? dbg->integer : 0,
                   dbg && dbg->integer ? "  (overlay draw modified)" : "");
    }
    Com_Printf("\n");
    Com_Printf("Last frame:\n");
    Com_Printf("  items classified:  %d\n", s_vi_perf_last.items_classified);
    Com_Printf("  item shell draws:  %d  (or pass 1 of combined)\n",
               s_vi_perf_last.item_shell_drawn);
    Com_Printf("  item tint  draws:  %d  (or pass 2 of combined)\n",
               s_vi_perf_last.item_tint_drawn);
    Com_Printf("  item emit separate draws:  %d  (legacy two-entity additive; styles 1/2 or batch path)\n",
               s_vi_perf_last.item_emit_drawn);
    Com_Printf("  item emit combined entities: %d  (RF_VIS_EMIT_COMBINED fold-in; shell+tint style on legacy)\n",
               s_vi_perf_last.item_emit_combined_entities);
    Com_Printf("  player highlights: %d\n", s_vi_perf_last.player_drawn);
    int last_total_overlay = s_vi_perf_last.item_shell_drawn
                           + s_vi_perf_last.item_tint_drawn
                           + s_vi_perf_last.item_emit_drawn;
    Com_Printf("  TOTAL overlay drawn entities (separate path): %d\n", last_total_overlay);
    Com_Printf("\n");
    Com_Printf("Refresh-side (cumulative since reset / startup):\n");
    Com_Printf("  RF_VIS_COMBINED entities drawn:    %u\n", r_vis_combined_drawn);
    Com_Printf("  RF_VIS_COMBINED validation failed: %u (fail-loud fallback)\n",
               r_vis_combined_fallback);
    Com_Printf("  RF_VIS_EMIT_COMBINED entities drawn: %u\n", r_vis_emit_combined_drawn);
    Com_Printf("  RF_VIS_EMIT_COMBINED shell passes:   %u  (additive PASS 3)\n",
               r_vis_emit_combined_shell_passes);
    Com_Printf("  RF_VIS_EMIT_COMBINED tint  passes:   %u  (additive PASS 4)\n",
               r_vis_emit_combined_tint_passes);
    Com_Printf("  RF_VIS_EMIT_COMBINED validation failed: %u (fail-loud fallback)\n",
               r_vis_emit_combined_fallback);
    Com_Printf("  RF_VIS_FUSED_OVER entities drawn:   %u  (P2A: 4-pass collapsed to 2)\n",
               r_vis_fused_drawn);
    Com_Printf("  RF_VIS_FUSED_OVER shell passes:     %u  (PASS 1f)\n",
               r_vis_fused_shell_passes);
    Com_Printf("  RF_VIS_FUSED_OVER tint  passes:     %u  (PASS 2f)\n",
               r_vis_fused_tint_passes);
    Com_Printf("  RF_VIS_FUSED_OVER skipped (alpha sum > 1): %u\n",
               r_vis_fused_skipped_alpha);
    Com_Printf("  RF_VIS_FUSED_OVER skipped (fuse cvar off): %u\n",
               r_vis_fused_skipped_cvar);
    Com_Printf("  Overlay GL_DrawAliasModel entries: %u\n", r_vis_overlay_seen);
    Com_Printf("  Overlay culled out (CULL_OUT):     %u\n", r_vis_overlay_culled);
    Com_Printf("  Overlay qglDrawElements calls:     %u\n", r_vis_overlay_draw_calls);
    Com_Printf("  Overlay draws skipped (dbg mode 1): %u\n", r_vis_overlay_noop_skipped);
    Com_Printf("\n");
    Com_Printf("Option O Phase 2 (cl_vis_overlay_batch path):\n");
    Com_Printf("  V_AddVisOverlay queued (cur fr):   %d\n", r_num_vis_overlays);
    Com_Printf("  V_AddVisOverlay overflow drops:    %u\n", r_vis_overlay_overflow);
    Com_Printf("  Drained via legacy fallback:       %u\n", r_vis_overlay_drained_legacy);
    Com_Printf("\n");
    Com_Printf("Option O Phase 3 (instanced bucket builder):\n");
    Com_Printf("  Last frame:\n");
    Com_Printf("    buckets:                         %u\n", r_vis_overlay_buckets_per_frame);
    Com_Printf("    instances:                       %u\n", r_vis_overlay_instances_per_frame);
    Com_Printf("    max bucket size:                 %u\n", r_vis_overlay_max_bucket_size);
    Com_Printf("  Cumulative since reset:\n");
    Com_Printf("    singleton buckets (size==1):     %u\n", r_vis_overlay_singleton_buckets);
    Com_Printf("    culled before bucket:            %u\n", r_vis_overlay_culled_before_bucket);
    Com_Printf("    glDrawElementsInstanced calls:   %u\n", r_vis_overlay_instanced_calls);
    Com_Printf("    fallback to legacy single draws: %u\n", r_vis_overlay_fallback_draws);
    /* v9.2 — `shader compile failure latched` line removed: the
     * underlying r_vis_overlay_shader_compile_fail variable exists
     * as a placeholder gate in main.c::GL_RenderVisOverlays but is
     * not currently wired (no path actually sets it to 1).  Per
     * ChatGPT review, "either wire a real latch or remove the
     * claim" — picked remove for now to avoid misleading PO into
     * thinking the snapshot proves shader-compile health. */
    Com_Printf("\n");
    if (s_vi_perf_frames > 0) {
        Com_Printf("Average over %u frame(s) since reset:\n", s_vi_perf_frames);
        Com_Printf("  items classified:  %.1f / frame\n",
                   (double)s_vi_perf_acc.items_classified / s_vi_perf_frames);
        Com_Printf("  item shell draws:  %.1f / frame\n",
                   (double)s_vi_perf_acc.item_shell_drawn / s_vi_perf_frames);
        Com_Printf("  item tint  draws:  %.1f / frame\n",
                   (double)s_vi_perf_acc.item_tint_drawn / s_vi_perf_frames);
        Com_Printf("  item emit separate draws:  %.1f / frame\n",
                   (double)s_vi_perf_acc.item_emit_drawn / s_vi_perf_frames);
        Com_Printf("  item emit combined entities: %.1f / frame\n",
                   (double)s_vi_perf_acc.item_emit_combined_entities / s_vi_perf_frames);
        Com_Printf("  player highlights: %.1f / frame\n",
                   (double)s_vi_perf_acc.player_drawn / s_vi_perf_frames);
    } else {
        Com_Printf("(no frames sampled since last reset)\n");
    }
    Com_Printf("---------------------------------\n");
}

static void VI_PerfReset_f(void)
{
    memset(&s_vi_perf_acc, 0, sizeof(s_vi_perf_acc));
    s_vi_perf_frames = 0;
    /* Reset the refresh-side counters too so a fresh sample starts
     * clean. */
    r_vis_combined_drawn        = 0;
    r_vis_combined_fallback     = 0;
    r_vis_emit_combined_drawn        = 0;
    r_vis_emit_combined_shell_passes = 0;
    r_vis_emit_combined_tint_passes  = 0;
    r_vis_emit_combined_fallback     = 0;
    r_vis_fused_drawn                = 0;
    r_vis_fused_shell_passes         = 0;
    r_vis_fused_tint_passes          = 0;
    r_vis_fused_skipped_alpha        = 0;
    r_vis_fused_skipped_cvar         = 0;
    r_vis_overlay_seen          = 0;
    r_vis_overlay_culled        = 0;
    r_vis_overlay_draw_calls    = 0;
    r_vis_overlay_noop_skipped  = 0;
    /* Phase 2 of Option O — overlay queue counters. */
    r_vis_overlay_overflow      = 0;
    r_vis_overlay_drained_legacy = 0;
    /* Phase 3 of Option O — bucket builder / instanced draw counters.
     * Per-frame snapshot fields (buckets_per_frame, instances_per_frame,
     * max_bucket_size) are reset on the next GL_RenderVisOverlays
     * entry and so don't need explicit clearing here, but we wipe them
     * anyway so a `vis_perf` immediately after reset shows clean
     * zeros instead of the previous frame's last-frame snapshot. */
    r_vis_overlay_buckets_per_frame    = 0;
    r_vis_overlay_instances_per_frame  = 0;
    r_vis_overlay_max_bucket_size      = 0;
    r_vis_overlay_singleton_buckets    = 0;
    r_vis_overlay_culled_before_bucket = 0;
    r_vis_overlay_instanced_calls      = 0;
    r_vis_overlay_fallback_draws       = 0;
    /* Don't reset shader_compile_fail — it's latched to indicate that
     * the GLS_MESH_VIS_INSTANCED variant has been observed to fail
     * compile/link at least once.  Clearing would let the bucket
     * builder re-attempt compile and re-fail every frame. */
    Com_Printf("vis_perf accumulator reset.\n");
}
