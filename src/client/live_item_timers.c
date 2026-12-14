/*
Q2PRO-X 1.5 — live multiplayer item respawn timers.

See live_item_timers.h for the design and the anti-cheat boundary.
Standalone catalog + cvar/command surface + own-pickup detection +
honest fallback intervals + 2D HUD strip (Phase 1), extended in Phase 2
with a BSP spawn catalog, per-instance timers, PVS-only world
observation and stable BSP ordinals.

TZ Phase 1: doc/archive/specifications/tz_2026-07-02_q2prox_1_5_live_item_respawn_timers.md
TZ Phase 2: doc/archive/specifications/tz_2026-07-05_q2prox_1_5_live_item_timers_phase2_instance_ordinals.md

Anti-cheat boundary (binding): world observation is PVS-only — we only
ever consider entities present in the current client snapshot (exactly
what the player can already see). No server-only/hidden state, no
through-wall labels, no future/demo pre-scan. The BSP entitystring is
local map data used only as an identity map for spawn locations and
stable ordinals; it never starts a timer for an unobserved item by
itself.
*/

#include "client.h"
#include "arena_hud.h"
#include "custom_font.h"
#include "interface_font.h"
#include "live_item_timers.h"
#include "live_item_timer_auth.h"
#include "common/q2prox_modcfg_catalog.h"
#include "mod_ui.h"

/* Archived + mod-local: item timing policy is mod/server-rules
 * dependent, so it belongs to the Q2PRO-X per-mod cfg (TZ inherited
 * lesson).  Runtime learned intervals are NOT written to cfg. */
#define LIT_CVAR    (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

/* ---- catalog ------------------------------------------------------------ */

typedef enum {
    LIT_CAT_ARMOR = 0,
    LIT_CAT_HEALTH,
    LIT_CAT_POWERUP,
    LIT_CAT_WEAPON,
    LIT_CAT_MISC,
    LIT_CAT_COUNT
} lit_cat_t;

typedef struct {
    const char *id;        /* short console id: it_start <id> + cvar stem  */
    const char *name_en;
    const char *name_ru;
    const char *abbr;      /* short EN HUD label ("" = none) — PO's set     */
    const char *icon;      /* baseq2 2D pic (R_RegisterPic), reused names  */
    const char *classname; /* BSP entitystring classname (spawn catalog)   */
    const char *model_key; /* distinctive substring of the world model path*/
    lit_cat_t   cat;
    int         default_s; /* fallback respawn seconds (0 = none/unknown)  */
    bool        default_show;
} lit_item_t;

/* Icon names / model keys / classnames verified against baseq2 g_items.c.
 * abbr = the short code shown under the HUD icon when cl_it_hud_labels is on
 * (PO's list); "" means no label for that item.
 * NOTE model-key collision: shotgun path is models/weapons/g_shotg/tris.md2
 * and super shotgun g_shotg2/... — "g_shotg" is a prefix of "g_shotg2", so
 * the shotgun key uses the trailing "/" ("g_shotg/") to stay unambiguous
 * regardless of catalog order. */
static const lit_item_t lit_items[] = {
    /* id      name_en             name_ru                                             abbr   icon               classname                model_key       cat            s  show */
    { "ga",   "Green Armor",       "\xC7\xE5\xEB\xB8\xED\xE0\xFF \xE1\xF0\xEE\xED\xFF",     "GA",  "i_jacketarmor",     "item_armor_jacket",     "armor/jacket", LIT_CAT_ARMOR,   20, true  },
    { "ya",   "Yellow Armor",      "\xC6\xB8\xEB\xF2\xE0\xFF \xE1\xF0\xEE\xED\xFF",         "YA",  "i_combatarmor",     "item_armor_combat",     "armor/combat", LIT_CAT_ARMOR,   20, true  },
    { "ra",   "Red Armor",         "\xCA\xF0\xE0\xF1\xED\xE0\xFF \xE1\xF0\xEE\xED\xFF",     "RA",  "i_bodyarmor",       "item_armor_body",       "armor/body",   LIT_CAT_ARMOR,   20, true  },
    { "mh",   "Mega Health",       "\xCC\xE5\xE3\xE0-\xE0\xEF\xF2\xE5\xF7\xEA\xE0",         "MH",  "i_health",          "item_health_mega",      "mega_h",       LIT_CAT_HEALTH,   0, true  },
    { "quad", "Quad Damage",       "\xCA\xE2\xE0\xE4",                                       "Q",   "p_quad",            "item_quad",             "quaddama",     LIT_CAT_POWERUP, 60, true  },
    { "inv",  "Invulnerability",   "\xCD\xE5\xF3\xFF\xE7\xE2\xE8\xEC\xEE\xF1\xF2\xFC",       "P",   "p_invulnerability", "item_invulnerability",  "invulner",     LIT_CAT_POWERUP, 300, true },
    { "pws",  "Power Screen",      "\xD1\xE8\xEB\xEE\xE2\xEE\xE9 \xFD\xEA\xF0\xE0\xED",     "",    "i_powerscreen",     "item_power_screen",     "armor/screen", LIT_CAT_ARMOR,   60, true  },
    { "pwh",  "Power Shield",      "\xD1\xE8\xEB\xEE\xE2\xEE\xE9 \xF9\xE8\xF2",             "PS",  "i_powershield",     "item_power_shield",     "armor/shield", LIT_CAT_ARMOR,   60, true  },
    { "rl",   "Rocket Launcher",   "\xD0\xE0\xEA\xE5\xF2\xED\xE8\xF6\xE0",                   "RL",  "w_rlauncher",       "weapon_rocketlauncher", "g_rocket",     LIT_CAT_WEAPON,  30, true  },
    { "rail", "Railgun",           "\xD0\xE5\xE9\xEB\xE3\xE0\xED",                           "RG",  "w_railgun",         "weapon_railgun",        "g_rail",       LIT_CAT_WEAPON,  30, true  },
    { "bfg",  "BFG10K",            "BFG10K",                                                 "BFG", "w_bfg",             "weapon_bfg",            "g_bfg",        LIT_CAT_WEAPON,  30, true  },
    /* optional — default off (revisit after core acceptance) */
    { "sil",  "Silencer",          "\xC3\xEB\xF3\xF8\xE8\xF2\xE5\xEB\xFC",                   "",    "p_silencer",        "item_silencer",         "silencer",     LIT_CAT_POWERUP, 60, false },
    { "reb",  "Rebreather",        "\xC0\xEA\xE2\xE0\xEB\xE0\xED\xE3",                       "",    "p_rebreather",      "item_breather",         "breather",     LIT_CAT_POWERUP, 60, false },
    { "env",  "Environment Suit",  "\xC7\xE0\xF9\xE8\xF2\xED\xFB\xE9 \xEA\xEE\xF1\xF2\xFE\xEC", "", "p_envirosuit",     "item_enviro",           "enviro",       LIT_CAT_POWERUP, 60, false },
    { "adr",  "Adrenaline",        "\xC0\xE4\xF0\xE5\xED\xE0\xEB\xE8\xED",                   "A",   "p_adrenaline",      "item_adrenaline",       "adrenal",      LIT_CAT_POWERUP, 60, false },
    { "gl",   "Grenade Launcher",  "\xC3\xF0\xE0\xED\xE0\xF2\xEE\xEC\xB8\xF2",               "GL",  "w_glauncher",       "weapon_grenadelauncher","g_launch",     LIT_CAT_WEAPON,  30, false },
    { "hb",   "HyperBlaster",      "\xC3\xE8\xEF\xE5\xF0\xE1\xEB\xE0\xF1\xF2\xE5\xF0",       "HB",  "w_hyperblaster",    "weapon_hyperblaster",   "g_hyperb",     LIT_CAT_WEAPON,  30, false },
    { "cg",   "Chaingun",          "\xD7\xE5\xE9\xED\xE3\xE0\xED",                           "CG",  "w_chaingun",        "weapon_chaingun",       "g_chain",      LIT_CAT_WEAPON,  30, false },
    { "band", "Bandolier",         "\xCF\xE0\xF2\xF0\xEE\xED\xF2\xE0\xF8",                   "",    "p_bandolier",       "item_bandolier",        "items/band",   LIT_CAT_MISC,    60, false },
    { "pack", "Ammo Pack",         "\xD0\xFE\xEA\xE7\xE0\xEA",                               "",    "i_pack",            "item_pack",             "items/pack",   LIT_CAT_MISC,   180, false },
    { "sg",   "Shotgun",           "\xC4\xF0\xEE\xE1\xEE\xE2\xE8\xEA",                       "SG",  "w_shotgun",         "weapon_shotgun",        "g_shotg/",     LIT_CAT_WEAPON,  30, false },
    { "ssg",  "Super Shotgun",     "\xD1\xF3\xEF\xE5\xF0\xE4\xF0\xEE\xE1\xEE\xE2\xE8\xEA",   "SSG", "w_sshotgun",        "weapon_supershotgun",   "g_shotg2",     LIT_CAT_WEAPON,  30, false },
    { "mg",   "Machinegun",        "\xCF\xF3\xEB\xE5\xEC\xB8\xF2",                           "MG",  "w_machinegun",      "weapon_machinegun",     "g_machn",      LIT_CAT_WEAPON,  30, false },
    { "hg",   "Hand Grenades",     "\xD0\xF3\xF7\xED\xFB\xE5 \xE3\xF0\xE0\xED\xE0\xF2\xFB",   "HG",  "a_grenades",        "ammo_grenades",         "grenades/medium", LIT_CAT_WEAPON, 30, false },
};

#define LIT_COUNT   ((int)q_countof(lit_items))
#define LIT_MH_IDX  3

#define LIT_MAX_SPAWNS   256   /* BSP spawn records per map                 */
#define LIT_MAX_TIMERS   48    /* simultaneous active timers                */
/* Keep the established auto row independently of the mod's own HUD zoom. */
#define LIT_HUD_AUTO_Y        Q2PX_MOD_HUD_TOPRIGHT_INSET

static int lit_find_id(const char *id);

/* Classify a STAT_PICKUP_STRING pickup text to a catalog index by item id
 * (reorder-safe). Most-specific (multi-word / prefix) patterns first.
 * Returns -1 if not tracked. */
static int lit_classify_text(const char *text)
{
    if (!text || !text[0])
        return -1;
    const char *id = NULL;
    /* multi-word / disambiguating order first */
    if      (Q_stristr(text, "Mega Health"))      id = "mh";
    else if (Q_stristr(text, "Power Screen"))     id = "pws";
    else if (Q_stristr(text, "Power Shield"))     id = "pwh";
    else if (Q_stristr(text, "Jacket Armor"))     id = "ga";
    else if (Q_stristr(text, "Combat Armor"))     id = "ya";
    else if (Q_stristr(text, "Body Armor"))       id = "ra";
    else if (Q_stristr(text, "Environment Suit")) id = "env";
    else if (Q_stristr(text, "Rocket Launcher"))  id = "rl";
    else if (Q_stristr(text, "Grenade Launcher")) id = "gl";
    else if (Q_stristr(text, "Ammo Pack"))        id = "pack";
    else if (Q_stristr(text, "Super Shotgun"))    id = "ssg";  /* before Shotgun */
    else if (Q_stristr(text, "Shotgun"))          id = "sg";
    else if (Q_stristr(text, "Machinegun"))       id = "mg";
    /* single-word */
    else if (Q_stristr(text, "Quad"))             id = "quad";
    else if (Q_stristr(text, "Invulnerability"))  id = "inv";
    else if (Q_stristr(text, "Railgun"))          id = "rail";
    else if (Q_stristr(text, "BFG"))              id = "bfg";
    else if (Q_stristr(text, "Silencer"))         id = "sil";
    else if (Q_stristr(text, "Rebreather"))       id = "reb";
    else if (Q_stristr(text, "Adrenaline"))       id = "adr";
    else if (Q_stristr(text, "HyperBlaster"))     id = "hb";
    else if (Q_stristr(text, "Chaingun"))         id = "cg";
    else if (Q_stristr(text, "Bandolier"))        id = "band";
    else if (Q_stristr(text, "Grenades"))         id = "hg";   /* hand grenades ammo */
    else return -1;
    return lit_find_id(id);
}

/* Exact BSP entitystring classname → catalog index. */
static int lit_classify_classname(const char *cn)
{
    if (!cn || !cn[0])
        return -1;
    for (int i = 0; i < LIT_COUNT; i++)
        if (!Q_stricmp(cn, lit_items[i].classname))
            return i;
    return -1;
}

/* World model configstring path → catalog index (for matching visible
 * snapshot entities to spawns).  Substring match on the distinctive
 * model_key.  Returns -1 if not a tracked item model. */
static int lit_classify_model(const char *model)
{
    if (!model || !model[0])
        return -1;
    for (int i = 0; i < LIT_COUNT; i++)
        if (Q_stristr(model, lit_items[i].model_key))
            return i;
    return -1;
}

static int lit_find_id(const char *id)
{
    if (!id || !id[0])
        return -1;
    for (int i = 0; i < LIT_COUNT; i++)
        if (!Q_stricmp(id, lit_items[i].id))
            return i;
    return -1;
}

/* Per-item default HUD-show / sound-critical windows (TZ §8 default table). */
static void lit_default_windows(int idx, int *hud_s, int *snd_s)
{
    const char *id = lit_items[idx].id;
    if (!strcmp(id, "ga") || !strcmp(id, "ya") || !strcmp(id, "ra")) {
        *hud_s = 10; *snd_s = 10;                 /* armor */
    } else if (!strcmp(id, "mh")) {
        *hud_s = 15; *snd_s = 10;                 /* mega */
    } else if (!strcmp(id, "quad") || !strcmp(id, "inv")) {
        *hud_s = 20; *snd_s = 15;                 /* quad / invuln */
    } else if (!strcmp(id, "pws") || !strcmp(id, "pwh")) {
        *hud_s = 15; *snd_s = 10;                 /* power screen / shield */
    } else if (lit_items[idx].cat == LIT_CAT_WEAPON && strcmp(id, "hg")) {
        *hud_s = 10; *snd_s = 5;                  /* heavy weapons */
    } else {
        *hud_s = 5;  *snd_s = 5;                  /* hand grenades + optional */
    }
}

/* Parse a per-item color cvar. "inherit"/empty -> return false (use category
 * color). "#RRGGBB" (or "RRGGBB") -> fill r,g,b and return true. */
static bool lit_parse_color(const char *s, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (!s || !s[0] || !Q_stricmp(s, "inherit"))
        return false;
    if (*s == '#')
        s++;
    if (strlen(s) < 6)
        return false;
    unsigned v = 0;
    for (int i = 0; i < 6; i++) {
        char c = s[i];
        int d;
        if      (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = (v << 4) | (unsigned)d;
    }
    *r = (uint8_t)((v >> 16) & 0xff);
    *g = (uint8_t)((v >> 8)  & 0xff);
    *b = (uint8_t)( v        & 0xff);
    return true;
}

/* ---- cvars -------------------------------------------------------------- */

static cvar_t *cl_it;                /* master enable                        */
static cvar_t *cl_it_auto_own;       /* auto-start timer on own pickup       */
static cvar_t *cl_it_hud;            /* draw the HUD strip                   */
static cvar_t *cl_it_hud_in_menu;    /* keep strip below a transparent menu  */
static cvar_t *cl_it_reset_on_pov_change; /* clear timers on spectator switch */
static cvar_t *cl_it_hud_x;          /* -1 = auto (top-right)                */
static cvar_t *cl_it_hud_y;          /* -1 = auto                            */
static cvar_t *cl_it_hud_scale;
static cvar_t *timer_font;
static cvar_t *cl_it_hud_alpha;
static cvar_t *cl_it_hud_max;        /* max simultaneous cells               */
static cvar_t *cl_it_warn_s;         /* warn window (seconds before respawn) */
static cvar_t *cl_it_sound;          /* play optional warn sfx (code path)   */
static cvar_t *cl_it_sound_vol;
static cvar_t *cl_it_mh_fb_s;        /* Mega Health fallback seconds (0=off) */
static cvar_t *cl_it_mh_post_decay_s;/* Mega delay after health reaches 100  */
static cvar_t *cl_it_unknown_policy; /* 0 = hide unknowns, 1 = show '?'      */
static cvar_t *cl_it_default_s;      /* global fallback when per-item s==0   */
static cvar_t *cl_it_ready_hold_s;   /* keep a READY cell this long          */
static cvar_t *cl_it_learn;          /* per-instance learn gate (default 0)  */
static cvar_t *cl_it_debug;
static cvar_t *cl_it_defaults_ver;   /* one-shot local-cfg migration version */

/* Phase 2 world-observation cvars (opt-in). */
static cvar_t *cl_it_world_observe;      /* enable PVS-only world observation*/
static cvar_t *cl_it_ordinals;           /* draw BSP ordinals on the HUD     */
static cvar_t *cl_it_bsp_match_radius;   /* visible entity <-> BSP spawn      */
static cvar_t *cl_it_instance_cluster_radius; /* dedupe near BSP origins     */
static cvar_t *cl_it_pickup_attach_radius;    /* own pickup -> nearest spawn */
static cvar_t *cl_it_own_touch_radius;        /* vanished-at-feet = own take  */
static cvar_t *cl_it_world_debug;

/* HUD presentation (Phase 3). */
static cvar_t *cl_it_hud_labels;    /* show short EN abbr under the icon      */
static cvar_t *cl_it_hud_split;     /* split into per-class HUD strips        */
static cvar_t *cl_it_hud_blink;     /* blink+bloom the border in warn window   */
static cvar_t *cl_it_hud_icon_pulse;/* pulse+bloom the item icon (independent) */
static cvar_t *cl_it_hud_border_run;/* running lights around the border        */
static cvar_t *cl_it_hud_armor_x, *cl_it_hud_armor_y;   /* per-group position */
static cvar_t *cl_it_hud_pow_x,   *cl_it_hud_pow_y;     /* (-1 = auto stack)  */
static cvar_t *cl_it_hud_wpn_x,   *cl_it_hud_wpn_y;
static cvar_t *cl_it_hud_misc_x,  *cl_it_hud_misc_y;

static cvar_t *it_show[LIT_COUNT];   /* per-item show/track toggle           */
static cvar_t *it_secs[LIT_COUNT];   /* per-item fallback interval seconds   */
static cvar_t *it_hud[LIT_COUNT];    /* per-item HUD display enable          */
static cvar_t *it_hud_s[LIT_COUNT];  /* per-item HUD show window (seconds)   */
static cvar_t *it_snd[LIT_COUNT];    /* per-item sound enable                */
static cvar_t *it_snd_s[LIT_COUNT];  /* per-item sound/critical window (sec) */
static cvar_t *it_color[LIT_COUNT];  /* per-item cell color "#RRGGBB"|inherit*/

/* Per-item HUD/sound controls (Phase 3, original-TZ §8). */
static cvar_t *cl_it_hud_show_all;   /* ignore per-item HUD windows, show all */
static cvar_t *cl_it_sound_mode;     /* 0 off, 1 generic, 2 rich-with-fallback*/
static cvar_t *cl_it_sound_countdown;/* per-second countdown tick sounds      */
static cvar_t *cl_it_sound_up;       /* ready / item-is-up sound              */

/* ---- runtime state ------------------------------------------------------ */

/* A real map spawn point (identity + observed lifecycle). */
typedef struct {
    int      item_idx;
    int      ordinal;          /* 1-based per item_idx                       */
    vec3_t   origin;           /* BSP entitystring origin (identity)         */
    vec3_t   landed_origin;    /* stock droptofloor runtime anchor            */
    int      bsp_order;        /* entitystring order                         */

    /* PVS observation */
    bool     visible_now;
    bool     was_visible;
    bool     ever_seen;
    vec3_t   last_seen_origin; /* snapshot entity origin last frame it was
                                * visible (true drop-to-floor/bob position,
                                * used for the own-pickup touch test)        */
    unsigned last_visible_ms;
    unsigned taken_ms;         /* match clock of a confirmed OWN take       */
    unsigned learned_ms;       /* same-instance observed interval            */
    bool     mega_pending;      /* waiting for stock Mega health decay        */
    unsigned mega_pickup_ms;    /* trusted own-pickup time                    */
} lit_spawn_t;

/* Timer provenance (TZ live-timer-server-authorization §0.2/§3.2.1).  AUTO is 0
 * so any accidentally-unstamped slot fails toward "cancellable automatic", never
 * toward a protected manual; every real start path stamps this explicitly. */
#define LIT_SOURCE_AUTO   0
#define LIT_SOURCE_MANUAL 1

/* An active countdown, bound to a BSP spawn (or class-level). */
typedef struct {
    bool     active, known, ready, warned;
    bool     up_played;        /* ready/up sound already fired               */
    int      last_tick_s;      /* last whole-second announced (countdown sfx) */
    int      item_idx;
    int      spawn_idx;        /* -1 = class-level fallback timer            */
    int      ordinal;          /* 0 = none                                   */
    int      source;           /* LIT_SOURCE_MANUAL / LIT_SOURCE_AUTO        */
    unsigned start_ms, due_ms, interval_ms, ready_until_ms;
} lit_timer_t;

#define LIT_SFX_NUM_MAX  21    /* num/0..20.wav                              */
#define LIT_MEGA_MIN_DECAY_MS 5000u
#define LIT_MEGA_HEALTH_TARGET 100

#define LIT_VIEW_FREE_OBSERVER (-1)
#define LIT_VIEW_PLAYER        (-2)

typedef enum {
    LIT_MATCH_UNKNOWN, LIT_MATCH_PRELIVE, LIT_MATCH_LIVE, LIT_MATCH_ENDED
} lit_match_phase_t;

static struct {
    lit_timer_t timers[LIT_MAX_TIMERS];

    lit_spawn_t spawns[LIT_MAX_SPAWNS];
    int         spawn_count;
    int         type_spawn_count[LIT_COUNT];
    bool        bsp_parsed;

    bool        mod_held;                /* +it_mod                          */
    int         last_pickup_string;      /* own-pickup edge detection        */
    /* own quad (STAT_TIMER under the p_quad STAT_TIMER_ICON) of the last two
     * snapshots and what the newer one did to it (lit_track_quad) */
    int         quad_frame;
    int         quad_cur_s, quad_prev_s;
    unsigned    quad_cur_ms, quad_prev_ms;
    bool        quad_cur_icon, quad_prev_icon;
    bool        quad_rebase;             /* POV change/timeout: next is a baseline */
    bool        quad_ev_fresh;           /* a full quad was added             */
    bool        quad_ev_dropped;         /* a dropped quad's life was added   */
    bool        quad_ev_zero;            /* the icon appeared with 0 seconds  */
    float       quad_ev_left;            /* that dropped quad's seconds left  */
    int         quad_decided_frame;      /* snapshot whose quad pickup is decided */
    unsigned    quad_dropped_ms;         /* last dropped-quad pickup (lit_now) */
    bool        view_initialized;
    int         view_identity;           /* player/free observer/chase slot  */
    bool        world_rebase;            /* suppress transitions after POV   */
    bool        clock_initialized;
    bool        clock_paused;
    unsigned    clock_ms;                /* elapsed time excluding timeouts */
    unsigned    clock_realtime;
    lit_match_phase_t match_phase;
    bool        match_rebase_pending;
    int         match_boundary_frame;

    qhandle_t   icon[LIT_COUNT];
    qhandle_t   sfx_warn;                /* legacy generic warn (back-compat)*/
    qhandle_t   sfx_soon;                /* generic "soon" warning           */
    qhandle_t   sfx_up;                  /* generic "item is up"             */
    qhandle_t   sfx_num[LIT_SFX_NUM_MAX];/* countdown numbers                */
    qhandle_t   sfx_item[LIT_COUNT];     /* per-item voice (rich mode)       */
} lit;

/* OpenTDM keeps sending frames during timeout; neither client realtime nor
 * snapshot time is the match clock. STAT_TIMEOUT_STRING_INDEX (25) points
 * at CS_GENERAL+5 for the whole timeout, including the resume countdown.
 * Gate this protocol-specific slot so another mod's stat25 cannot freeze us.
 * A leftover timeout configstring alone is not an active timeout. */
static bool lit_match_paused(void)
{
    if (cls.state != ca_active || cls.demo.playback)
        return false;
    if (Q_stricmp(cl.gamedir, "opentdm") && Q_stricmp(cl.gamedir, "opentdm-x"))
        return false;
    return cl.frame.ps.stats[25] == cl.csr.general + 5 &&
           cl.frame.ps.stats[26] == cl.csr.general + 6;
}

/* One time domain for countdowns, warning sounds, ready retention, learned
 * respawn intervals and pending Mega Health. Called even with cl_it off, so
 * enabling timers or starting a manual timer inside a timeout cannot charge
 * the paused interval later. Repeated calls in one frame are harmless. */
static unsigned lit_now(void)
{
    // A local MVD is a broadcast, not cls.demo.playback. Use its playback
    // clock directly. It already includes timescale and stops on pause.
    int frame;
    unsigned realtime = cls.realtime;
    if (MVD_GetDemoStatus(NULL, NULL, &frame))
        realtime = frame > 0 ? (unsigned)(frame - 1) * BASE_FRAMETIME : 0;
    bool paused = CL_IsDemoPlaybackPaused() || lit_match_paused();
    if (!lit.clock_initialized) {
        lit.clock_ms = realtime;
        lit.clock_initialized = true;
    } else if (!lit.clock_paused) {
        lit.clock_ms += realtime - lit.clock_realtime;
    }
    lit.clock_realtime = realtime;
    lit.clock_paused = paused;
    return lit.clock_ms;
}

/* Automatic live timers describe pickups made by the local player.  A
 * spectator has no own pickups: chase-camera stats belong to the watched
 * player, while free-fly camera coordinates must never satisfy the
 * vanished-at-feet test.  Keep this predicate shared by the frame gate and
 * the creation wrappers so a future automatic call site cannot bypass it. */
static bool lit_is_spectator(void)
{
    return cl.frame.ps.stats[STAT_SPECTATOR] != 0 ||
           cl.frame.ps.pmove.pm_type == PM_SPECTATOR ||
           (info_spectator && info_spectator->integer);
}

/* ---- BSP spawn catalog -------------------------------------------------- */

#define LIT_ITEM_DROP_DISTANCE 128.0f
#define LIT_ITEM_HALF_SIZE     15.0f

/* BSP entity origins are editor identities, not necessarily the coordinates
 * sent in snapshots.  Stock baseq2 runs every item through droptofloor with a
 * 30-unit box and a 128-unit downward trace before linking it.  Derive that
 * same stable runtime anchor once per map so a legitimate item is not rejected
 * merely because the mapper placed it well above the floor (cor_ffa_d BFG:
 * z=320 -> about z=223).  This runs on the main thread during map setup; the
 * legacy CM_BoxTrace scratch is therefore safe here. */
static void lit_drop_spawn_to_floor(const vec3_t origin, vec3_t landed_origin)
{
    VectorCopy(origin, landed_origin);
    if (!cl.bsp)
        return;

    vec3_t mins, maxs, end;
    VectorSet(mins, -LIT_ITEM_HALF_SIZE, -LIT_ITEM_HALF_SIZE,
              -LIT_ITEM_HALF_SIZE);
    VectorSet(maxs, LIT_ITEM_HALF_SIZE, LIT_ITEM_HALF_SIZE,
              LIT_ITEM_HALF_SIZE);
    VectorCopy(origin, end);
    end[2] -= LIT_ITEM_DROP_DISTANCE;

    trace_t tr;
    CM_BoxTrace(&tr, origin, end, mins, maxs, cl.bsp->nodes,
                MASK_SOLID, cl.csr.extended);
    if (!tr.startsolid)
        VectorCopy(tr.endpos, landed_origin);
}

static bool lit_parse_vec3(const char *s, vec3_t out)
{
    return sscanf(s, "%f %f %f", &out[0], &out[1], &out[2]) == 3;
}

static int lit_nearest_spawn(int item_idx, const vec3_t origin, float radius)
{
    int best = -1;
    float best_d2 = radius * radius;
    for (int i = 0; i < lit.spawn_count; i++) {
        if (lit.spawns[i].item_idx != item_idx)
            continue;
        float d2 = DistanceSquared(origin, lit.spawns[i].origin);
        if (d2 <= best_d2) {
            best_d2 = d2;
            best = i;
        }
    }
    return best;
}

/* Match a live snapshot/player position to the permanent map item's actual
 * post-droptofloor anchor.  Once the item has been observed, its authoritative
 * snapshot position is even better and also covers a map item carried by a
 * moving brush.  The small configured 3D radius remains the dropped/corpse
 * rejection boundary; only the anchor is corrected. */
static int lit_nearest_runtime_spawn(int item_idx, const vec3_t origin,
                                     float radius)
{
    int best = -1;
    float best_d2 = radius * radius;
    for (int i = 0; i < lit.spawn_count; i++) {
        const lit_spawn_t *sp = &lit.spawns[i];
        if (sp->item_idx != item_idx)
            continue;
        const vec_t *anchor = sp->ever_seen
            ? sp->last_seen_origin : sp->landed_origin;
        float d2 = DistanceSquared(origin, anchor);
        if (d2 <= best_d2) {
            best_d2 = d2;
            best = i;
        }
    }
    return best;
}

static int lit_spawn_by_ordinal(int item_idx, int ordinal)
{
    for (int i = 0; i < lit.spawn_count; i++)
        if (lit.spawns[i].item_idx == item_idx && lit.spawns[i].ordinal == ordinal)
            return i;
    return -1;
}

/* Parse cl.bsp->entitystring once per map into the spawn catalog.  Pattern
 * borrowed (standalone, not shared) from emissive_lights.c. */
static void lit_parse_bsp(void)
{
    lit.spawn_count = 0;
    memset(lit.type_spawn_count, 0, sizeof(lit.type_spawn_count));
    lit.bsp_parsed = true;   /* mark attempted even if empty */

    if (!cl.bsp || !cl.bsp->entitystring)
        return;

    float cluster = cl_it_instance_cluster_radius
        ? Cvar_ClampValue(cl_it_instance_cluster_radius, 1, 512) : 64.0f;

    const char *p = cl.bsp->entitystring;
    char block[8192];
    int order = 0;

    while (*p) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (*p != '{') break;
        p++;
        size_t blen = 0;
        while (*p && *p != '}' && blen < sizeof(block) - 1)
            block[blen++] = *p++;
        block[blen] = 0;
        /* Oversized block (rare, e.g. a huge worldspawn value): skip the
         * remainder up to the closing brace so the parser resyncs instead
         * of aborting the whole catalog. */
        while (*p && *p != '}') p++;
        if (*p == '}') p++;

        char classname[64] = "";
        vec3_t origin = { 0, 0, 0 };
        bool has_origin = false;
        const char *bp = block;

        while (*bp) {
            while (*bp == ' ' || *bp == '\t' || *bp == '\r' || *bp == '\n') bp++;
            if (*bp != '"') break;
            bp++;
            char key[64]; size_t klen = 0;
            while (*bp && *bp != '"' && klen < sizeof(key) - 1) key[klen++] = *bp++;
            key[klen] = 0;
            if (*bp == '"') bp++;
            while (*bp == ' ' || *bp == '\t') bp++;
            if (*bp != '"') break;
            bp++;
            char val[256]; size_t vlen = 0;
            while (*bp && *bp != '"' && vlen < sizeof(val) - 1) val[vlen++] = *bp++;
            val[vlen] = 0;
            if (*bp == '"') bp++;

            if (!strcmp(key, "classname"))
                Q_strlcpy(classname, val, sizeof(classname));
            else if (!strcmp(key, "origin"))
                has_origin = lit_parse_vec3(val, origin);
        }

        order++;
        if (!has_origin || !classname[0])
            continue;
        int idx = lit_classify_classname(classname);
        if (idx < 0)
            continue;
        /* Dedupe near-duplicate origins of the same type (some maps stack
         * markers).  Keep the first in entitystring order. */
        if (lit_nearest_spawn(idx, origin, cluster) >= 0)
            continue;
        if (lit.spawn_count >= LIT_MAX_SPAWNS)
            break;

        lit_spawn_t *sp = &lit.spawns[lit.spawn_count++];
        memset(sp, 0, sizeof(*sp));
        sp->item_idx  = idx;
        sp->bsp_order = order;
        sp->ordinal   = ++lit.type_spawn_count[idx];  /* stable, entitystring order */
        VectorCopy(origin, sp->origin);
        lit_drop_spawn_to_floor(origin, sp->landed_origin);
    }

    if (cl_it_world_debug && cl_it_world_debug->integer)
        Com_Printf("live timers: parsed %d BSP item spawns\n", lit.spawn_count);
}

static void lit_ensure_bsp(void)
{
    if (!lit.bsp_parsed && cl.bsp)
        lit_parse_bsp();
}

/* STAT_PICKUP_STRING identifies only an item type.  A dropped weapon uses the
 * same text/model as a permanent map weapon, so automatic timing is allowed
 * only when the pickup happened at a known BSP spawn of that type.  This is a
 * conservative client-only trust boundary: dynamic/drop items outside a real
 * map spawn are ignored, while manual it_start remains available everywhere. */
static int lit_resolve_own_pickup_spawn(int item_idx)
{
    lit_ensure_bsp();
    if (item_idx < 0 || item_idx >= LIT_COUNT || !lit.spawn_count)
        return -1;

    float radius = cl_it_own_touch_radius
        ? Cvar_ClampValue(cl_it_own_touch_radius, 16, 128) : 64.0f;
    return lit_nearest_runtime_spawn(item_idx, cl.playerEntityOrigin, radius);
}

/* ---- interval resolution ------------------------------------------------ */

/* Resolve the respawn interval (ms) for (item, spawn).  Priority:
 * explicit seconds override > per-instance learned (only when cl_it_learn
 * and bound to a concrete spawn) > per-item fallback > (mh special) >
 * global fallback.  Mega Health never inherits the global fallback (Q10).
 * *known is false when nothing gives a real interval. */
/* Sane ceiling for any configured/override interval — clamps every
 * seconds source uniformly so a mis-set cvar (e.g. cl_it_ga_s 4300000)
 * cannot overflow now+interval into a bogus tiny due time. */
#define LIT_MAX_INTERVAL_S  3600

static unsigned lit_secs_to_ms(int s)
{
    if (s < 0) s = 0;
    if (s > LIT_MAX_INTERVAL_S) s = LIT_MAX_INTERVAL_S;
    return (unsigned)s * 1000u;
}

static unsigned lit_resolve_interval(int item_idx, int spawn_idx,
                                     int override_secs, bool *known)
{
    *known = false;
    if (override_secs > 0) {
        *known = true;
        return lit_secs_to_ms(override_secs);
    }
    if (cl_it_learn && cl_it_learn->integer && spawn_idx >= 0 &&
        lit.spawns[spawn_idx].learned_ms > 0) {
        *known = true;
        return lit.spawns[spawn_idx].learned_ms;   /* already [5,300] s */
    }
    int s = it_secs[item_idx] ? it_secs[item_idx]->integer : 0;
    if (s > 0) {
        *known = true;
        return lit_secs_to_ms(s);
    }
    if (item_idx == LIT_MH_IDX) {
        int fb = cl_it_mh_fb_s ? cl_it_mh_fb_s->integer : 0;
        if (fb > 0) {
            *known = true;
            return lit_secs_to_ms(fb);
        }
        return 0; /* no fake fixed countdown */
    }
    int g = cl_it_default_s ? cl_it_default_s->integer : 0;
    if (g > 0) {
        *known = true;
        return lit_secs_to_ms(g);
    }
    return 0;
}

/* ---- timer control ------------------------------------------------------ */

static int lit_find_timer(int item_idx, int spawn_idx)
{
    for (int i = 0; i < LIT_MAX_TIMERS; i++)
        if (lit.timers[i].active &&
            lit.timers[i].item_idx == item_idx &&
            lit.timers[i].spawn_idx == spawn_idx)
            return i;
    return -1;
}

/* Reuse the (item,spawn) slot if present, else the first free slot, else evict —
 * source-aware (TZ §3.2.1 rule 4): an AUTO start may evict only another AUTO (if
 * all slots are manual it is dropped, slot < 0); a MANUAL start also prefers an
 * AUTO victim, and only when every slot is manual falls back to the existing
 * largest-remaining manual eviction. */
static int lit_alloc_timer(int item_idx, int spawn_idx, int source)
{
    int slot = lit_find_timer(item_idx, spawn_idx);
    if (slot >= 0)
        return slot;
    for (int i = 0; i < LIT_MAX_TIMERS; i++)
        if (!lit.timers[i].active)
            return i;
    int worst_auto = -1;  unsigned worst_auto_due = 0;
    int worst_any = 0;    unsigned worst_any_due = 0;
    for (int i = 0; i < LIT_MAX_TIMERS; i++) {
        if (lit.timers[i].due_ms >= worst_any_due) {
            worst_any_due = lit.timers[i].due_ms; worst_any = i;
        }
        if (lit.timers[i].source == LIT_SOURCE_AUTO &&
            lit.timers[i].due_ms >= worst_auto_due) {
            worst_auto_due = lit.timers[i].due_ms; worst_auto = i;
        }
    }
    if (worst_auto >= 0)
        return worst_auto;               /* both MANUAL and AUTO prefer an auto victim */
    if (source == LIT_SOURCE_MANUAL)
        return worst_any;                /* all manual: manual may evict manual */
    return -1;                           /* all manual + incoming AUTO -> drop */
}

/* The sole timer-creation entry.  `source` carries provenance; MANUAL has strict
 * priority in the class/instance dedup below and in eviction, so an automatic
 * start can never restart, downgrade, clear or evict a manual timer (TZ §3.2.1).
 * Do not call directly — use the manual/auto wrappers below. */
static void lit_start_timer(int item_idx, int spawn_idx, int override_secs, int source)
{
    if (item_idx < 0 || item_idx >= LIT_COUNT)
        return;

    /* --- source-aware class/instance collision precedence (TZ §3.2.1) --- */
    if (spawn_idx >= 0) {
        /* incoming exact instance */
        int exact = lit_find_timer(item_idx, spawn_idx);
        if (exact >= 0 && lit.timers[exact].source == LIT_SOURCE_MANUAL &&
            source == LIT_SOURCE_AUTO)
            return;                       /* rule 1: auto cannot restart a manual slot */
        int cl_slot = lit_find_timer(item_idx, -1);
        if (cl_slot >= 0) {
            if (lit.timers[cl_slot].source == LIT_SOURCE_MANUAL &&
                source == LIT_SOURCE_AUTO)
                return;                   /* rule 2: auto instance cannot mutate a manual class */
            memset(&lit.timers[cl_slot], 0, sizeof(lit.timers[cl_slot]));
        }
    } else {
        /* incoming class-level */
        int manual_instance = -1;
        bool auto_instance = false;
        for (int i = 0; i < LIT_MAX_TIMERS; i++) {
            if (!lit.timers[i].active || lit.timers[i].item_idx != item_idx ||
                lit.timers[i].spawn_idx < 0)
                continue;
            if (lit.timers[i].source == LIT_SOURCE_MANUAL) manual_instance = i;
            else auto_instance = true;
        }
        if (source == LIT_SOURCE_AUTO) {
            if (manual_instance >= 0 || auto_instance)
                return;                   /* rule 3: auto class suppressed by any instance */
        } else {
            /* rule 3: a manual class start must not be lost behind auto instances —
             * remove conflicting auto instances, then create the manual class
             * timer (unless a manual instance already covers the item). */
            for (int i = 0; i < LIT_MAX_TIMERS; i++)
                if (lit.timers[i].active && lit.timers[i].item_idx == item_idx &&
                    lit.timers[i].spawn_idx >= 0 &&
                    lit.timers[i].source == LIT_SOURCE_AUTO)
                    memset(&lit.timers[i], 0, sizeof(lit.timers[i]));
            if (manual_instance >= 0)
                return;                   /* manual instance covers it; no duplicate class */
        }
    }

    bool known;
    unsigned interval = lit_resolve_interval(item_idx, spawn_idx, override_secs, &known);
    unsigned now = lit_now();
    int ordinal = (spawn_idx >= 0) ? lit.spawns[spawn_idx].ordinal : 0;

    int slot = lit_alloc_timer(item_idx, spawn_idx, source);
    if (slot < 0)
        return;                           /* rule 4: no evictable slot for an auto start */
    lit_timer_t *t = &lit.timers[slot];

    if (!known) {
        if (cl_it_unknown_policy && cl_it_unknown_policy->integer) {
            memset(t, 0, sizeof(*t));
            t->active    = true;
            t->known     = false;
            t->item_idx  = item_idx;
            t->spawn_idx = spawn_idx;
            t->ordinal   = ordinal;
            t->source    = source;
            t->start_ms  = now;
        } else {
            memset(t, 0, sizeof(*t));
            Com_Printf("live timers: '%s' has no known respawn interval "
                       "(set cl_it_%s_s, it_start %s <seconds>, or "
                       "cl_it_unknown_policy 1)\n",
                       lit_items[item_idx].id, lit_items[item_idx].id,
                       lit_items[item_idx].id);
        }
        return;
    }

    memset(t, 0, sizeof(*t));
    t->active      = true;
    t->known       = true;
    t->item_idx    = item_idx;
    t->spawn_idx   = spawn_idx;
    t->ordinal     = ordinal;
    t->source      = source;
    t->start_ms    = now;
    t->interval_ms = interval;
    t->due_ms      = now + interval;

    if (cl_it_debug && cl_it_debug->integer)
        Com_Printf("live timers: start %s#%d +%us %s\n",
                   lit_items[item_idx].id, ordinal, interval / 1000u,
                   source == LIT_SOURCE_MANUAL ? "manual" : "auto");
}

/* The two explicit creation wrappers (TZ §3.2): a caller must choose manual or
 * auto.  Manual never queries authorization and is never server/site-gated; auto
 * both consults LiveITAuth_AutoAllowed() and stamps LIT_SOURCE_AUTO. */
static void lit_start_manual(int item_idx, int spawn_idx, int override_secs)
{
    lit_start_timer(item_idx, spawn_idx, override_secs, LIT_SOURCE_MANUAL);
}

static void lit_start_auto(int item_idx, int spawn_idx)
{
    if (lit_is_spectator() || !LiveITAuth_AutoAllowed())
        return;
    lit_start_timer(item_idx, spawn_idx, 0, LIT_SOURCE_AUTO);
}

static void lit_start_auto_override(int item_idx, int spawn_idx, int seconds)
{
    if (lit_is_spectator() || !LiveITAuth_AutoAllowed())
        return;
    lit_start_timer(item_idx, spawn_idx, seconds, LIT_SOURCE_AUTO);
}

static bool lit_mega_has_fixed_interval(int spawn_idx)
{
    bool known = false;
    (void)lit_resolve_interval(LIT_MH_IDX, spawn_idx, 0, &known);
    return known;
}

static void lit_arm_pending_mega(int spawn_idx)
{
    if (lit_is_spectator() || !LiveITAuth_AutoAllowed() || spawn_idx < 0 ||
        spawn_idx >= lit.spawn_count ||
        lit.spawns[spawn_idx].item_idx != LIT_MH_IDX)
        return;

    lit_spawn_t *sp = &lit.spawns[spawn_idx];
    if (!sp->mega_pending) {
        sp->mega_pending = true;
        sp->mega_pickup_ms = lit_now();
        if (cl_it_debug && cl_it_debug->integer)
            Com_Printf("live timers: Mega#%d waiting for health decay\n",
                       sp->ordinal);
    }
}

/* Authorization loss (server/site deny, cl_it/cl_it_auto_own off) cancels ONLY
 * automatic timers; every manual timer keeps ticking, drawing and sounding.
 * Called from the auth module. */
void LiveIT_CancelAutoTimers(void)
{
    for (int i = 0; i < LIT_MAX_TIMERS; i++)
        if (lit.timers[i].active && lit.timers[i].source == LIT_SOURCE_AUTO)
            memset(&lit.timers[i], 0, sizeof(lit.timers[i]));
    for (int i = 0; i < lit.spawn_count; i++) {
        lit.spawns[i].mega_pending = false;
        lit.spawns[i].mega_pickup_ms = 0;
    }
}

static void lit_cancel_timer_slot(int slot)
{
    if (slot >= 0 && slot < LIT_MAX_TIMERS)
        memset(&lit.timers[slot], 0, sizeof(lit.timers[slot]));
}

/* Cancel all timers of a type (optionally only a specific ordinal). */
static int lit_cancel_type(int item_idx, int ordinal)
{
    int n = 0;
    for (int i = 0; i < LIT_MAX_TIMERS; i++) {
        if (!lit.timers[i].active || lit.timers[i].item_idx != item_idx)
            continue;
        if (ordinal > 0 && lit.timers[i].ordinal != ordinal)
            continue;
        memset(&lit.timers[i], 0, sizeof(lit.timers[i]));
        n++;
    }
    if (item_idx == LIT_MH_IDX) {
        for (int i = 0; i < lit.spawn_count; i++) {
            lit_spawn_t *sp = &lit.spawns[i];
            if (sp->item_idx != item_idx ||
                (ordinal > 0 && sp->ordinal != ordinal) || !sp->mega_pending)
                continue;
            sp->mega_pending = false;
            sp->mega_pickup_ms = 0;
            n++;
        }
    }
    return n;
}

static void lit_cancel_all(void)
{
    memset(lit.timers, 0, sizeof(lit.timers));
    for (int i = 0; i < lit.spawn_count; i++) {
        lit.spawns[i].mega_pending = false;
        lit.spawns[i].mega_pickup_ms = 0;
    }
}

/* Is the exact permanent spawn still occupied in the current parsed frame?
 *
 * This is deliberately based on observed snapshot reality, not only dmflags:
 * remote/modded servers may omit the flag or implement a weapons-stay rule of
 * their own.  STAT_PICKUP_STRING and cl.frame are from the same atomic server
 * frame, so a weapon which is still present at the resolved permanent spawn
 * has not entered a respawn lifecycle and must not receive an AUTO timer. */
static bool lit_spawn_occupied_in_snapshot(int spawn_idx)
{
    if (spawn_idx < 0 || spawn_idx >= lit.spawn_count)
        return false;

    const lit_spawn_t *wanted = &lit.spawns[spawn_idx];
    float match_r = cl_it_bsp_match_radius
        ? Cvar_ClampValue(cl_it_bsp_match_radius, 1, 512) : 64.0f;

    for (int pnum = 0; pnum < cl.frame.numEntities; pnum++) {
        int j = (cl.frame.firstEntity + pnum) & PARSE_ENTITIES_MASK;
        const centity_state_t *state = &cl.entityStates[j];
        if (state->modelindex <= 0 || state->modelindex >= cl.csr.max_models)
            continue;
        const char *model = cl.configstrings[cl.csr.models + state->modelindex];
        int item_idx = lit_classify_model(model);
        if (item_idx != wanted->item_idx)
            continue;
        if (lit_nearest_runtime_spawn(item_idx, state->origin, match_r) == spawn_idx)
            return true;
    }
    return false;
}

/* ---- dropped quad (Proto, 2026-10-03) ---------------------------------- */

/* Full quad time of a fresh pickup: SECS_TO_FRAMES(30) in baseq2, OpenTDM and
 * OpenTDM-X Use_Quad. */
#define LIT_QUAD_FULL_S 30

static int lit_quad_idx(void)
{
    static int idx = -2;
    if (idx == -2)
        idx = lit_find_id("quad");
    return idx;
}

/* The local player's own quad in the current snapshot: true while the timer
 * icon is p_quad (also in its last second, when *secs is 0). */
static bool lit_quad_icon(int *secs)
{
    int icon = cl.frame.ps.stats[STAT_TIMER_ICON];
    *secs = 0;
    if (icon <= 0 || icon >= cl.csr.max_images)
        return false;
    const char *name = cl.configstrings[cl.csr.images + icon];
    if (!name || Q_stricmp(name, "p_quad"))
        return false;
    *secs = cl.frame.ps.stats[STAT_TIMER] > 0 ? cl.frame.ps.stats[STAT_TIMER] : 0;
    return true;
}

/* Once per snapshot, before the pickup detectors: what this snapshot did to
 * the own quad.
 *   fresh   - a full quad appeared, or was added on top of an active one;
 *   dropped - a dying holder's quad (used instantly with its own remaining
 *             life) appeared or was added on top with 1..28 s: quad_ev_left;
 *   zero    - the icon appeared with 0 whole seconds: a dropped quad in its
 *             last second, never a fresh one.
 * Whole seconds hide less than a second, so a quad that adds under a second
 * on top of an active one shows no event at all. */
static void lit_track_quad(void)
{
    if (cl.frame.number == lit.quad_frame)
        return;
    lit.quad_prev_s = lit.quad_cur_s;
    lit.quad_prev_ms = lit.quad_cur_ms;
    lit.quad_prev_icon = lit.quad_cur_icon;
    lit.quad_cur_icon = lit_quad_icon(&lit.quad_cur_s);
    lit.quad_cur_ms = lit_now();
    lit.quad_frame = cl.frame.number;
    lit.quad_ev_fresh = lit.quad_ev_dropped = lit.quad_ev_zero = false;
    lit.quad_ev_left = 0;
    if (lit.quad_rebase) {
        lit.quad_rebase = false;    /* another POV / after a timeout: baseline */
        return;
    }
    if (!lit.quad_cur_icon)
        return;

    float added;
    if (!lit.quad_prev_icon) {
        if (lit.quad_cur_s == 0) {
            lit.quad_ev_zero = true;
            return;
        }
        added = lit.quad_cur_s + 0.5f;      /* its life is cur .. cur + 1 s */
    } else {
        float elapsed = lit.quad_cur_ms >= lit.quad_prev_ms
            ? (lit.quad_cur_ms - lit.quad_prev_ms) / 1000.0f : 0.0f;
        float before = lit.quad_prev_s - elapsed;
        added = lit.quad_cur_s - (before > 0 ? before : 0);
        if (added < 1.0f)
            return;                         /* the countdown's own jitter */
    }
    if (added >= LIT_QUAD_FULL_S - 1.5f) {
        lit.quad_ev_fresh = true;
    } else {
        lit.quad_ev_dropped = true;
        lit.quad_ev_left = added;
    }
}

#define LIT_QUAD_FRESH    0   /* from its spawn: inventory or instant use    */
#define LIT_QUAD_DROPPED  1   /* a dying holder's quad, *left_s seconds left */

/* An own quad pickup in this snapshot: LIT_QUAD_FRESH when a full quad was
 * added, or nothing was added and no quad is active (a pickup into the
 * inventory); LIT_QUAD_DROPPED with *left_s; -1 when its remaining life cannot
 * be read (a zero-second icon, or nothing visible added under an active quad):
 * no automatic timer then. */
static int lit_quad_pickup_kind(float *left_s)
{
    *left_s = lit.quad_ev_left;
    if (lit.quad_ev_dropped)
        return LIT_QUAD_DROPPED;
    if (lit.quad_ev_fresh)
        return LIT_QUAD_FRESH;
    if (lit.quad_ev_zero || lit.quad_cur_icon)
        return -1;
    return LIT_QUAD_FRESH;
}

/* The quad seconds, the pickup message and the vanish of a quad at the
 * player's feet can all report the same pickup.  It is decided once per
 * snapshot, by whichever reports it first; later reporters get -2. */
static int lit_quad_claim(float *left_s)
{
    if (lit.quad_decided_frame == lit.quad_frame) {
        *left_s = 0;
        return -2;
    }
    lit.quad_decided_frame = lit.quad_frame;
    return lit_quad_pickup_kind(left_s);
}

/* The quad spawn a dropped quad belongs to: the one near the player, else the
 * map's only quad spawn; -1 when it cannot be named. */
static int lit_quad_spawn_for_drop(int idx)
{
    int spawn_idx = lit_resolve_own_pickup_spawn(idx);
    if (spawn_idx >= 0 || lit.type_spawn_count[idx] != 1)
        return spawn_idx;
    for (int i = 0; i < lit.spawn_count; i++)
        if (lit.spawns[i].item_idx == idx)
            return i;
    return -1;
}

/* A dropped quad picked up: its spawn's countdown runs from the ORIGINAL take,
 * (full - left) seconds ago, never from this pickup.  Unknown spawn, unknown
 * interval or a quad that must already be back: no timer. */
static void lit_on_dropped_quad(int idx, float left_s)
{
    lit.quad_dropped_ms = lit_now();
    int spawn_idx = lit_quad_spawn_for_drop(idx);
    bool known = false;
    unsigned interval = spawn_idx >= 0 ? lit_resolve_interval(idx, spawn_idx, 0, &known) : 0;
    unsigned aged = (unsigned)((LIT_QUAD_FULL_S - left_s) * 1000.0f);
    if (spawn_idx < 0 || !known || aged >= interval) {
        if (cl_it_world_debug && cl_it_world_debug->integer)
            Com_Printf("live timers: dropped quad (%.0fs left) - no timer (%s)\n", left_s,
                       spawn_idx < 0 ? "no quad spawn can be named" :
                       !known ? "no known interval" : "the quad is already back");
        return;
    }
    lit.spawns[spawn_idx].taken_ms = 0;   /* not our take of the spawn: never learn */
    lit_start_auto(idx, spawn_idx);       /* spectator/authorization gates inside */
    int slot = lit_find_timer(idx, spawn_idx);
    if (slot < 0 || !lit.timers[slot].known || lit.timers[slot].source != LIT_SOURCE_AUTO) {
        if (cl_it_world_debug && cl_it_world_debug->integer)
            Com_Printf("live timers: dropped quad (%.0fs left) - no automatic timer "
                       "(spectator, not authorized or a manual timer)\n", left_s);
        return;
    }
    lit_timer_t *t = &lit.timers[slot];
    t->start_ms -= aged;
    t->due_ms = t->start_ms + t->interval_ms;
    if (cl_it_world_debug && cl_it_world_debug->integer)
        Com_Printf("live timers: dropped quad (%.0fs left) - Quad#%d taken %.1fs ago, back in %.1fs\n",
                   left_s, lit.spawns[spawn_idx].ordinal, aged / 1000.0f,
                   (t->due_ms - lit_now()) / 1000.0f);
}

/* Own pickup seen via STAT_PICKUP_STRING.  The stat carries only the item type,
 * so trust it only after resolving a nearby permanent BSP spawn.  This rejects
 * dropped/corpse weapons instead of fabricating a class-level auto timer.  A
 * permanent weapon which remains visibly present is weapons-stay, not a
 * respawn, and is rejected as well. */
static void lit_on_own_pickup(int idx)
{
    if (idx < 0 || idx >= LIT_COUNT)
        return;
    if (!cl_it_auto_own || !cl_it_auto_own->integer)
        return;
    if (!it_show[idx] || !it_show[idx]->integer)
        return;

    if (idx == lit_quad_idx()) {
        float left_s;
        int kind = lit_quad_claim(&left_s);
        if (kind == LIT_QUAD_DROPPED) {
            lit_on_dropped_quad(idx, left_s);
            return;
        }
        if (kind != LIT_QUAD_FRESH) {
            if (kind == -1 && cl_it_world_debug && cl_it_world_debug->integer)
                Com_Printf("live timers: quad pickup with unreadable remaining life "
                           "(zero seconds, or stacked under an active quad) - no timer\n");
            return;
        }
    }

    int spawn_idx = lit_resolve_own_pickup_spawn(idx);
    if (spawn_idx < 0) {
        if (cl_it_world_debug && cl_it_world_debug->integer)
            Com_Printf("live timers: ignored untrusted own pickup '%s' "
                       "(no nearby BSP spawn)\n", lit_items[idx].id);
        return;
    }

    if (lit_items[idx].cat == LIT_CAT_WEAPON &&
        lit_spawn_occupied_in_snapshot(spawn_idx)) {
        if (cl_it_world_debug && cl_it_world_debug->integer)
            Com_Printf("live timers: ignored persistent weapon '%s' at BSP spawn #%d "
                       "(still present after pickup)\n",
                       lit_items[idx].id, lit.spawns[spawn_idx].ordinal);
        return;
    }

    lit.spawns[spawn_idx].taken_ms = lit_now();
    if (idx == LIT_MH_IDX && !lit_mega_has_fixed_interval(spawn_idx))
        lit_arm_pending_mega(spawn_idx);
    else
        lit_start_auto(idx, spawn_idx);
}

/* Stock baseq2 Mega Health is not a fixed pickup-to-respawn interval.  Its
 * server think begins no earlier than five seconds after pickup, decays excess
 * health toward 100, then schedules the item 20 seconds later.  Once the local
 * POV reaches that transition, start an ordinary exact-instance AUTO timer. */
static void lit_update_pending_mega(void)
{
    unsigned now = lit_now();
    int health = cl.frame.ps.stats[STAT_HEALTH];

    for (int i = 0; i < lit.spawn_count; i++) {
        lit_spawn_t *sp = &lit.spawns[i];
        if (!sp->mega_pending)
            continue;
        if (!cl_it_auto_own || !cl_it_auto_own->integer ||
            !LiveITAuth_AutoAllowed()) {
            sp->mega_pending = false;
            sp->mega_pickup_ms = 0;
            continue;
        }
        if (now - sp->mega_pickup_ms < LIT_MEGA_MIN_DECAY_MS ||
            health > LIT_MEGA_HEALTH_TARGET)
            continue;

        int seconds = cl_it_mh_post_decay_s
            ? (int)Cvar_ClampValue(cl_it_mh_post_decay_s, 1, 300) : 20;
        sp->mega_pending = false;
        sp->mega_pickup_ms = 0;
        lit_start_auto_override(LIT_MH_IDX, i, seconds);
    }
}

/* ---- world observation (PVS-only) --------------------------------------- */

/* A learned interval is trusted only when it is close to the item's configured
 * fallback (within max(4 s, 25%)). This is the safety net that guarantees no
 * residual PVS-absence "time you were away" value can ever drive a countdown
 * beyond a sane range — the class of bug that produced 34/48/111 s. */
static bool lit_learned_plausible(int item_idx, unsigned delta_ms)
{
    int fb = it_secs[item_idx] ? it_secs[item_idx]->integer : 0;
    if (item_idx == LIT_MH_IDX) {
        if (fb <= 0)
            fb = cl_it_mh_fb_s ? cl_it_mh_fb_s->integer : 0;
        if (fb <= 0)
            return false;   /* dynamic Mega varies with excess-health decay */
    } else if (fb <= 0) {
        fb = cl_it_default_s ? cl_it_default_s->integer : 0;
    }
    if (fb <= 0)
        return false;   /* no reference interval → do not trust a learned value */
    unsigned fb_ms = (unsigned)fb * 1000u;
    unsigned tol = fb_ms / 4;
    if (tol < 4000u) tol = 4000u;
    unsigned lo = (fb_ms > tol) ? fb_ms - tol : 0;
    unsigned hi = fb_ms + tol;
    return delta_ms >= lo && delta_ms <= hi;
}

static void lit_observe_world(void)
{
    if (!cl_it_world_observe || !cl_it_world_observe->integer)
        return;
    lit_ensure_bsp();
    if (!lit.spawn_count)
        return;

    unsigned now = lit_now();
    bool rebase = lit.world_rebase;
    float match_r = cl_it_bsp_match_radius
        ? Cvar_ClampValue(cl_it_bsp_match_radius, 1, 512) : 64.0f;
    float touch_r = cl_it_own_touch_radius
        ? Cvar_ClampValue(cl_it_own_touch_radius, 16, 128) : 64.0f;

    for (int i = 0; i < lit.spawn_count; i++) {
        lit.spawns[i].was_visible = lit.spawns[i].visible_now;
        lit.spawns[i].visible_now = false;
    }

    /* Snapshot pass — PVS-only: only entities in the current client frame. */
    for (int pnum = 0; pnum < cl.frame.numEntities; pnum++) {
        int j = (cl.frame.firstEntity + pnum) & PARSE_ENTITIES_MASK;
        const centity_state_t *s1 = &cl.entityStates[j];
        if (s1->modelindex <= 0 || s1->modelindex >= cl.csr.max_models)
            continue;
        const char *model = cl.configstrings[cl.csr.models + s1->modelindex];
        int idx = lit_classify_model(model);
        if (idx < 0)
            continue;
        int sp = lit_nearest_runtime_spawn(idx, s1->origin, match_r);
        if (sp < 0)
            continue;   /* unmatched -> dropped/corpse item, ignored (Q5) */
        lit.spawns[sp].visible_now = true;
        lit.spawns[sp].ever_seen = true;
        lit.spawns[sp].last_visible_ms = now;
        VectorCopy(s1->origin, lit.spawns[sp].last_seen_origin);
    }

    /* A spectator POV change swaps the entire snapshot/PVS in one frame.  Seed
     * the new visibility baseline without interpreting that swap as dozens of
     * pickups or respawns. */
    if (rebase) {
        for (int i = 0; i < lit.spawn_count; i++) {
            lit.spawns[i].was_visible = lit.spawns[i].visible_now;
            lit.spawns[i].taken_ms = 0;
        }
        lit.world_rebase = false;
        return;
    }

    /* Transitions. */
    for (int i = 0; i < lit.spawn_count; i++) {
        lit_spawn_t *sp = &lit.spawns[i];
        if (sp->was_visible && !sp->visible_now) {
            /* It vanished from our PVS. If it disappeared right at the local
             * player's feet, the LOCAL player took it — a reliable per-instance
             * own-pickup that (unlike STAT_PICKUP_STRING) distinguishes two
             * identical items taken back-to-back. Otherwise someone else took
             * it or it merely left our PVS (walk-away) — never learn from that. */
            float d = Distance(cl.playerEntityOrigin, sp->last_seen_origin);
            if (d <= touch_r && sp->item_idx == lit_quad_idx()) {
                /* A quad at our feet may be a dropped one lying by the spawn:
                 * the same once-per-snapshot decision as the pickup message
                 * and the quad seconds (-2: one of them already decided). */
                float left_s;
                int kind = lit_quad_claim(&left_s);
                bool autos = cl_it_auto_own && cl_it_auto_own->integer &&
                             it_show[sp->item_idx] && it_show[sp->item_idx]->integer;
                if (kind != -2)
                    sp->taken_ms = kind == LIT_QUAD_FRESH ? now : 0;
                if (autos && kind == LIT_QUAD_FRESH)
                    lit_start_auto(sp->item_idx, i);
                else if (autos && kind == LIT_QUAD_DROPPED)
                    lit_on_dropped_quad(sp->item_idx, left_s);
            } else if (d <= touch_r) {
                sp->taken_ms = now;   /* confirmed own take → may learn */
                if (cl_it_auto_own && cl_it_auto_own->integer &&
                    it_show[sp->item_idx] && it_show[sp->item_idx]->integer) {
                    if (sp->item_idx == LIT_MH_IDX &&
                        !lit_mega_has_fixed_interval(i))
                        lit_arm_pending_mega(i);
                    else
                        lit_start_auto(sp->item_idx, i);
                }
            } else {
                /* Foreign pickup OR we merely walked/looked away — the client
                 * cannot tell these apart from the snapshot, so we never start a
                 * timer here and never learn from it. (An auto-on-seen mode was
                 * removed: it fired on ordinary PVS churn and slapped bogus
                 * countdowns on untouched items.) */
                sp->taken_ms = 0;
            }
        } else if (!sp->was_visible && sp->visible_now) {
            /* Respawned (we can see it again). Learn a same-instance interval
             * ONLY from a confirmed own take, bounded and cross-checked against
             * the item's fallback, then retire this instance's timer (the item
             * is back, so any countdown — including an unknown '?' — is stale). */
            if (sp->taken_ms) {
                unsigned delta = now - sp->taken_ms;
                if (delta >= 5000u && delta <= 300000u &&
                    lit_learned_plausible(sp->item_idx, delta))
                    sp->learned_ms = delta;
                sp->taken_ms = 0;
            }
            sp->mega_pending = false;
            sp->mega_pickup_ms = 0;
            int slot = lit_find_timer(sp->item_idx, i);
            if (slot >= 0)
                lit_cancel_timer_slot(slot);
        }
    }
}

/* ---- commands ----------------------------------------------------------- */

static void lit_cmd_arg_complete(genctx_t *ctx, int argnum)
{
    if (argnum != 1)
        return;
    for (int i = 0; i < LIT_COUNT; i++)
        Prompt_AddMatch(ctx, lit_items[i].id);
}

static bool lit_parse_uint(const char *s, int *out)
{
    if (!s || !s[0])
        return false;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return false;
    *out = atoi(s);
    return true;
}

/*
 * it_start <id> [seconds | ordinal | nearest]
 *   - "nearest": bind to the nearest trusted instance to the player.
 *   - a bare number N: when world observation is on and N is a valid
 *     ordinal for that type (1..spawn count), it addresses that instance;
 *     otherwise it is a seconds override.
 *   - +it_mod held: cancels the resolved timer instead of starting it.
 */
static void LiveIT_Start_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: it_start <id> [seconds|ordinal|nearest]\n");
        return;
    }
    int idx = lit_find_id(Cmd_Argv(1));
    if (idx < 0) {
        Com_Printf("live timers: unknown item id '%s' (see it_info)\n", Cmd_Argv(1));
        return;
    }

    bool world = cl_it_world_observe && cl_it_world_observe->integer;
    if (world)
        lit_ensure_bsp();

    int spawn = -1;
    int override_secs = 0;

    if (Cmd_Argc() >= 3) {
        const char *a = Cmd_Argv(2);
        int v;
        if (!Q_stricmp(a, "nearest")) {
            spawn = world ? lit_nearest_runtime_spawn(idx, cl.playerEntityOrigin, 100000.0f) : -1;
        } else if (lit_parse_uint(a, &v)) {
            if (world && v >= 1 && v <= lit.type_spawn_count[idx]) {
                spawn = lit_spawn_by_ordinal(idx, v);  /* ordinal addressing */
            } else {
                override_secs = v;                      /* seconds override  */
                if (override_secs > 600) override_secs = 600;
                if (world)
                    spawn = lit_nearest_runtime_spawn(idx, cl.playerEntityOrigin,
                        cl_it_pickup_attach_radius
                        ? Cvar_ClampValue(cl_it_pickup_attach_radius, 1, 2048) : 200.0f);
            }
        } else {
            Com_Printf("usage: it_start <id> [seconds|ordinal|nearest]\n");
            return;
        }
    }

    if (lit.mod_held) {
        int slot = lit_find_timer(idx, spawn);
        if (slot >= 0)
            lit_cancel_timer_slot(slot);
        else
            lit_cancel_type(idx, spawn >= 0 ? lit.spawns[spawn].ordinal : 0);
    } else {
        lit_start_manual(idx, spawn, override_secs);   /* never server/site-gated */
    }
}

/*
 * it_cancel <id|all> [ordinal]
 */
static void LiveIT_Cancel_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: it_cancel <id|all> [ordinal]\n");
        return;
    }
    if (!Q_stricmp(Cmd_Argv(1), "all")) {
        lit_cancel_all();
        return;
    }
    int idx = lit_find_id(Cmd_Argv(1));
    if (idx < 0) {
        Com_Printf("live timers: unknown item id '%s' (see it_info)\n", Cmd_Argv(1));
        return;
    }
    int ordinal = 0;
    if (Cmd_Argc() >= 3)
        (void)lit_parse_uint(Cmd_Argv(2), &ordinal);
    lit_cancel_type(idx, ordinal);
}

static void LiveIT_Reset_f(void)
{
    lit_cancel_all();
    for (int i = 0; i < lit.spawn_count; i++) {
        lit.spawns[i].visible_now = false;
        lit.spawns[i].was_visible = false;
        lit.spawns[i].taken_ms = 0;
        lit.spawns[i].learned_ms = 0;
    }
    Com_Printf("live timers: cleared active timers and learned intervals\n");
}

static void LiveIT_Menu_f(void)
{
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_live_item_timers\n");
}

static void lit_info_active(void)
{
    unsigned now = lit_now();
    Com_Printf("active timers:\n");
    int n = 0;
    for (int i = 0; i < LIT_MAX_TIMERS; i++) {
        const lit_timer_t *t = &lit.timers[i];
        if (!t->active)
            continue;
        char st[24];
        if (t->ready)
            Q_strlcpy(st, "READY", sizeof(st));
        else if (!t->known)
            Q_strlcpy(st, "?", sizeof(st));
        else {
            unsigned rem = (t->due_ms > now) ? (t->due_ms - now) : 0;
            Q_snprintf(st, sizeof(st), "%us", (rem + 999) / 1000u);
        }
        Com_Printf("  %-5s #%-2d %-6s %-5s %s\n",
                   lit_items[t->item_idx].id, t->ordinal,
                   t->source == LIT_SOURCE_MANUAL ? "manual" : "auto",
                   t->spawn_idx >= 0 ? "bsp" : "class", st);
        n++;
    }
    if (!n)
        Com_Printf("  (none)\n");
}

static void lit_info_world(void)
{
    lit_ensure_bsp();
    Com_Printf("world observe %d, ordinals %d, map spawns %d\n",
               cl_it_world_observe ? cl_it_world_observe->integer : 0,
               cl_it_ordinals ? cl_it_ordinals->integer : 0,
               lit.spawn_count);
    for (int i = 0; i < LIT_COUNT; i++)
        if (lit.type_spawn_count[i] > 0)
            Com_Printf("  %-5s spawns=%d\n", lit_items[i].id, lit.type_spawn_count[i]);
    for (int i = 0; i < lit.spawn_count; i++) {
        const lit_spawn_t *sp = &lit.spawns[i];
        Com_Printf("  %-5s #%-2d seen=%d vis=%d learn=%us land=%.0f %.0f %.0f bsp=%.0f %.0f %.0f\n",
                   lit_items[sp->item_idx].id, sp->ordinal,
                   sp->ever_seen, sp->visible_now, sp->learned_ms / 1000u,
                   sp->landed_origin[0], sp->landed_origin[1], sp->landed_origin[2],
                   sp->origin[0], sp->origin[1], sp->origin[2]);
    }
}

static void LiveIT_Info_f(void)
{
    const char *sub = Cmd_Argc() >= 2 ? Cmd_Argv(1) : "";
    if (!Q_stricmp(sub, "active")) {
        lit_info_active();
        return;
    }
    if (!Q_stricmp(sub, "world") || !Q_stricmp(sub, "bsp") ||
        !Q_stricmp(sub, "instances")) {
        lit_info_world();
        return;
    }

    Com_Printf("Q2PRO-X live item timers  (cl_it %d, auto_own %d, hud %d, world %d)\n",
               cl_it ? cl_it->integer : 0,
               cl_it_auto_own ? cl_it_auto_own->integer : 0,
               cl_it_hud ? cl_it_hud->integer : 0,
               cl_it_world_observe ? cl_it_world_observe->integer : 0);
    Com_Printf("%-5s %-18s %-4s %-6s %-7s\n", "id", "item", "show", "fb_s", "spawns");
    for (int i = 0; i < LIT_COUNT; i++)
        Com_Printf("%-5s %-18s %-4d %-6d %-7d\n",
                   lit_items[i].id, lit_items[i].name_en,
                   it_show[i] ? it_show[i]->integer : 0,
                   it_secs[i] ? it_secs[i]->integer : 0,
                   lit.type_spawn_count[i]);
    LiveITAuth_PrintInfo();
    Com_Printf("(it_info active | it_info world for details)\n");
}

static void LiveIT_ModDown_f(void)
{
    lit.mod_held = true;
}

static void LiveIT_ModUp_f(void)
{
    lit.mod_held = false;
}

static const cmdreg_t lit_cmds[] = {
    { "it_start",  LiveIT_Start_f,  lit_cmd_arg_complete },
    { "it_cancel", LiveIT_Cancel_f, lit_cmd_arg_complete },
    { "it_info",   LiveIT_Info_f },
    { "it_reset",  LiveIT_Reset_f },
    { "it_menu",   LiveIT_Menu_f },
    { "+it_mod",   LiveIT_ModDown_f },
    { "-it_mod",   LiveIT_ModUp_f },
    { NULL }
};

/* ---- lifecycle ---------------------------------------------------------- */

void LiveIT_Init(void)
{
    memset(&lit, 0, sizeof(lit));

    timer_font = Cvar_Get("cl_timers_font_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    CustomFont_Bind(CUSTOM_FONT_TIMERS, "cl_timers_font");
    cl_it                = Cvar_Get("cl_it",                "0",    LIT_CVAR);
    cl_it_auto_own       = Cvar_Get("cl_it_auto_own",       "1",    LIT_CVAR);
    cl_it_hud            = Cvar_Get("cl_it_hud",            "1",    LIT_CVAR);
    cl_it_hud_in_menu    = Cvar_Get("cl_it_hud_in_menu",    "1",    LIT_CVAR);
    cl_it_reset_on_pov_change = Cvar_Get("cl_it_reset_on_pov_change", "1", LIT_CVAR);
    cl_it_hud_x          = Cvar_Get("cl_it_hud_x",         "-1",    LIT_CVAR);
    cl_it_hud_y          = Cvar_Get("cl_it_hud_y",         "-1",    LIT_CVAR);
    cl_it_hud_scale      = Cvar_Get("cl_it_hud_scale",      "1.0",  LIT_CVAR);
    cl_it_hud_alpha      = Cvar_Get("cl_it_hud_alpha",      "1.0",  LIT_CVAR);
    cl_it_hud_max        = Cvar_Get("cl_it_hud_max",        "8",    LIT_CVAR);
    cl_it_warn_s         = Cvar_Get("cl_it_warn_s",         "3",    LIT_CVAR);
    cl_it_sound          = Cvar_Get("cl_it_sound",          "0",    LIT_CVAR);
    cl_it_sound_vol      = Cvar_Get("cl_it_sound_vol",      "1.0",  LIT_CVAR);
    cl_it_mh_fb_s        = Cvar_Get("cl_it_mh_fb_s",        "0",    LIT_CVAR);
    cl_it_mh_post_decay_s = Cvar_Get("cl_it_mh_post_decay_s", "20",  LIT_CVAR);
    cl_it_unknown_policy = Cvar_Get("cl_it_unknown_policy", "0",    LIT_CVAR);
    cl_it_default_s      = Cvar_Get("cl_it_default_s",      "30",   LIT_CVAR);
    cl_it_ready_hold_s   = Cvar_Get("cl_it_ready_hold_s",   "5",    LIT_CVAR);
    cl_it_learn          = Cvar_Get("cl_it_learn",          "0",    LIT_CVAR);
    cl_it_debug          = Cvar_Get("cl_it_debug",          "0",    LIT_CVAR);
    cl_it_defaults_ver   = Cvar_Get("cl_it_defaults_ver",   "0",    LIT_CVAR);

    cl_it_world_observe           = Cvar_Get("cl_it_world_observe",           "0",   LIT_CVAR);
    cl_it_ordinals                = Cvar_Get("cl_it_ordinals",                "1",   LIT_CVAR);
    cl_it_bsp_match_radius        = Cvar_Get("cl_it_bsp_match_radius",        "64",  LIT_CVAR);
    cl_it_instance_cluster_radius = Cvar_Get("cl_it_instance_cluster_radius", "64",  LIT_CVAR);
    cl_it_pickup_attach_radius    = Cvar_Get("cl_it_pickup_attach_radius",    "200", LIT_CVAR);
    cl_it_own_touch_radius        = Cvar_Get("cl_it_own_touch_radius",        "64",  LIT_CVAR);
    cl_it_world_debug             = Cvar_Get("cl_it_world_debug",             "0",   LIT_CVAR);

    cl_it_hud_labels = Cvar_Get("cl_it_hud_labels", "0", LIT_CVAR);
    cl_it_hud_split  = Cvar_Get("cl_it_hud_split",  "0", LIT_CVAR);
    cl_it_hud_blink       = Cvar_Get("cl_it_hud_blink",       "0", LIT_CVAR);
    cl_it_hud_icon_pulse  = Cvar_Get("cl_it_hud_icon_pulse",  "0", LIT_CVAR);
    cl_it_hud_border_run  = Cvar_Get("cl_it_hud_border_run",  "0", LIT_CVAR);
    cl_it_hud_armor_x = Cvar_Get("cl_it_hud_armor_x", "-1", LIT_CVAR);
    cl_it_hud_armor_y = Cvar_Get("cl_it_hud_armor_y", "-1", LIT_CVAR);
    cl_it_hud_pow_x   = Cvar_Get("cl_it_hud_pow_x",   "-1", LIT_CVAR);
    cl_it_hud_pow_y   = Cvar_Get("cl_it_hud_pow_y",   "-1", LIT_CVAR);
    cl_it_hud_wpn_x   = Cvar_Get("cl_it_hud_wpn_x",   "-1", LIT_CVAR);
    cl_it_hud_wpn_y   = Cvar_Get("cl_it_hud_wpn_y",   "-1", LIT_CVAR);
    cl_it_hud_misc_x  = Cvar_Get("cl_it_hud_misc_x",  "-1", LIT_CVAR);
    cl_it_hud_misc_y  = Cvar_Get("cl_it_hud_misc_y",  "-1", LIT_CVAR);

    cl_it_hud_show_all    = Cvar_Get("cl_it_hud_show_all",    "1", LIT_CVAR);
    cl_it_sound_mode      = Cvar_Get("cl_it_sound_mode",      "1", LIT_CVAR);
    cl_it_sound_countdown = Cvar_Get("cl_it_sound_countdown", "1", LIT_CVAR);
    cl_it_sound_up        = Cvar_Get("cl_it_sound_up",        "1", LIT_CVAR);

    /* Table-generated per-item cvars (Q3: generated is allowed). */
    for (int i = 0; i < LIT_COUNT; i++) {
        char name[64], def[16];
        int hud_s, snd_s;
        lit_default_windows(i, &hud_s, &snd_s);
        Q_snprintf(name, sizeof(name), "cl_it_%s_show", lit_items[i].id);
        it_show[i] = Cvar_Get(name, lit_items[i].default_show ? "1" : "0", LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_s", lit_items[i].id);
        Q_snprintf(def, sizeof(def), "%d", lit_items[i].default_s);
        it_secs[i] = Cvar_Get(name, def, LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_hud", lit_items[i].id);
        it_hud[i] = Cvar_Get(name, "1", LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_hud_s", lit_items[i].id);
        Q_snprintf(def, sizeof(def), "%d", hud_s);
        it_hud_s[i] = Cvar_Get(name, def, LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_snd", lit_items[i].id);
        it_snd[i] = Cvar_Get(name, "1", LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_snd_s", lit_items[i].id);
        Q_snprintf(def, sizeof(def), "%d", snd_s);
        it_snd_s[i] = Cvar_Get(name, def, LIT_CVAR);
        Q_snprintf(name, sizeof(name), "cl_it_%s_color", lit_items[i].id);
        it_color[i] = Cvar_Get(name, "inherit", LIT_CVAR);
    }

    Cmd_Register(lit_cmds);
}

void LiveIT_Shutdown(void)
{
    Cmd_Deregister(lit_cmds);
    memset(&lit, 0, sizeof(lit));
}

void LiveIT_Reset(void)
{
    /* Wipe on map change / disconnect: timers, spawn catalog, learned
     * state, pickup debounce.  Nothing here persists. */
    lit_cancel_all();
    lit.spawn_count = 0;
    lit.bsp_parsed = false;
    memset(lit.spawns, 0, sizeof(lit.spawns));
    memset(lit.type_spawn_count, 0, sizeof(lit.type_spawn_count));
    lit.last_pickup_string = 0;
    lit.quad_frame = 0;
    lit.quad_cur_s = lit.quad_prev_s = 0;
    lit.quad_cur_ms = lit.quad_prev_ms = lit.quad_dropped_ms = 0;
    lit.quad_cur_icon = lit.quad_prev_icon = false;
    lit.quad_ev_fresh = lit.quad_ev_dropped = lit.quad_ev_zero = false;
    lit.quad_ev_left = 0;
    lit.quad_decided_frame = -1;
    lit.quad_rebase = true;
    lit.mod_held = false;
    lit.view_initialized = false;
    lit.view_identity = LIT_VIEW_PLAYER;
    lit.world_rebase = true;
    lit.clock_initialized = false;
    lit.clock_paused = false;
    lit.clock_ms = lit.clock_realtime = 0;
    lit.match_phase = LIT_MATCH_UNKNOWN;
    lit.match_rebase_pending = false;
    lit.match_boundary_frame = 0;
}

/* Consume the ordered server signal, not HUD wording, a local clock or IPC.
 * Configstrings can cross Countdown -> Match between two rendered frames.
 * Preserve the BSP/media catalog but discard all knowledge from the old game. */
void LiveIT_Configstring(int index, const char *value)
{
    lit_match_phase_t next;

    if (cls.demo.playback || index != cl.csr.general + 6 ||
        (Q_stricmp(cl.gamedir, "opentdm") && Q_stricmp(cl.gamedir, "opentdm-x")))
        return;
    if (!Q_stricmp(value, "Warmup") || !Q_stricmp(value, "Countdown"))
        next = LIT_MATCH_PRELIVE;
    else if (!Q_stricmp(value, "Match") || !Q_stricmp(value, "Overtime"))
        next = LIT_MATCH_LIVE;
    else if (!Q_stricmp(value, "Match End"))
        next = LIT_MATCH_ENDED;
    else
        return;

    bool start = next == LIT_MATCH_LIVE &&
                 (lit.match_phase == LIT_MATCH_PRELIVE || lit.match_phase == LIT_MATCH_ENDED);
    lit.match_phase = next;
    if (!start)
        return; // initial join, duplicate status, timeout and overtime are not new games

    lit_cancel_all();
    for (int i = 0; i < lit.spawn_count; i++) {
        lit_spawn_t *sp = &lit.spawns[i];
        sp->visible_now = sp->was_visible = sp->ever_seen = false;
        sp->last_visible_ms = sp->taken_ms = sp->learned_ms = 0;
        sp->mega_pending = false;
        sp->mega_pickup_ms = 0;
    }
    lit.last_pickup_string = 0;
    lit.quad_frame = 0;
    lit.quad_cur_s = lit.quad_prev_s = 0;
    lit.quad_cur_ms = lit.quad_prev_ms = lit.quad_dropped_ms = 0;
    lit.quad_cur_icon = lit.quad_prev_icon = false;
    lit.quad_ev_fresh = lit.quad_ev_dropped = lit.quad_ev_zero = false;
    lit.quad_ev_left = 0;
    lit.quad_decided_frame = -1;
    lit.quad_rebase = true;
    lit.world_rebase = true;
    lit.view_initialized = false;
    // The status may arrive before the next snapshot. Do not replay the last
    // warmup pickup/PVS while waiting for the first snapshot of the new game.
    lit.match_rebase_pending = true;
    lit.match_boundary_frame = cl.frame.number;
    if (cl_it_debug && cl_it_debug->integer)
        Com_Printf("live timers: new match; cleared timers and pickup history\n");
}

void LiveIT_OnSeek(void)
{
    LiveIT_Reset();
    // The local broadcast may not have sent its destination snapshot yet.
    lit.match_rebase_pending = true;
    lit.match_boundary_frame = cl.frame.number;
}

void LiveIT_RegisterMedia(void)
{
    for (int i = 0; i < LIT_COUNT; i++)
        lit.icon[i] = R_RegisterPic(lit_items[i].icon);
    /* cl.bsp is valid by CL_PrepRefresh time; parse the spawn catalog for
     * the new map (also re-attempted lazily by lit_ensure_bsp). */
    lit.bsp_parsed = false;
    lit_ensure_bsp();
}

void LiveIT_RegisterSounds(void)
{
    /* Optional local sfx — ALL silent-fallback: a missing file returns handle
     * 0 and playback is skipped (TZ §9, code paths only, no placeholder WAVs).
     * Cached once per registration cycle; never re-registered per frame. */
    lit.sfx_warn = S_RegisterSound("q2prox/it/warn.wav");
    lit.sfx_soon = S_RegisterSound("q2x/tm/sys/soon.wav");
    lit.sfx_up   = S_RegisterSound("q2x/tm/sys/up.wav");
    for (int n = 1; n < LIT_SFX_NUM_MAX; n++) {
        char path[32];
        Q_snprintf(path, sizeof(path), "q2x/tm/num/%d.wav", n);
        lit.sfx_num[n] = S_RegisterSound(path);
    }
    for (int i = 0; i < LIT_COUNT; i++) {
        char path[48];
        Q_snprintf(path, sizeof(path), "q2x/tm/item/%s.wav", lit_items[i].id);
        lit.sfx_item[i] = S_RegisterSound(path);
    }
}

/* ---- one-shot local-cfg migration --------------------------------------- */

/* Some archived per-item fallback intervals shipped with wrong values that are
 * now saved in users' local cfgs (inv 60, pws 20, pwh 20). Correcting the
 * catalog defaults alone does not fix an existing cfg, so migrate the known
 * old-bad values once (guarded by cl_it_defaults_ver). Only a value still equal
 * to the old-bad default is touched, so a user's intentional value is kept.
 * Runs after config load (first frame), regardless of the master switch. */
static void lit_migrate_defaults(void)
{
    if (!cl_it_defaults_ver || cl_it_defaults_ver->integer >= 1)
        return;
    static const struct { const char *id; int bad; int good; } fix[] = {
        { "inv", 60, 300 }, { "pws", 20, 60 }, { "pwh", 20, 60 },
    };
    for (int i = 0; i < (int)q_countof(fix); i++) {
        int idx = lit_find_id(fix[i].id);
        if (idx >= 0 && it_secs[idx] && it_secs[idx]->integer == fix[i].bad)
            Cvar_SetInteger(it_secs[idx], fix[i].good, FROM_CODE);
    }
    Cvar_SetInteger(cl_it_defaults_ver, 1, FROM_CODE);
}

/* ---- per-frame tick ----------------------------------------------------- */

/* Per-item HUD show-window / sound-critical window in seconds. A per-item
 * value of 0 falls back to the global cl_it_warn_s (back-compat). */
static int lit_hud_window(int idx)
{
    int w = it_hud_s[idx] ? it_hud_s[idx]->integer : 0;
    if (w <= 0)
        w = cl_it_warn_s ? (int)Cvar_ClampValue(cl_it_warn_s, 0, 600) : 10;
    return w;
}

static int lit_snd_window(int idx)
{
    int w = it_snd_s[idx] ? it_snd_s[idx]->integer : 0;
    if (w <= 0)
        w = cl_it_warn_s ? (int)Cvar_ClampValue(cl_it_warn_s, 0, 600) : 5;
    return w;
}

static void lit_play(qhandle_t sfx)
{
    if (!sfx)
        return;
    float vol = cl_it_sound_vol ? Cvar_ClampValue(cl_it_sound_vol, 0, 1) : 1.0f;
    S_StartSound(NULL, cl.clientNum + 1, 0, sfx, vol, ATTN_NONE, 0);
}

/* Keep timers scoped to the player whose POV produced their pickup stats.
 * STAT_CHASE is the legacy/baseq2 identity; Q2PRO enhanced frames also carry
 * the viewed client in frame.clientNum.  A free observer is a separate scope. */
static void lit_handle_view_transition(bool spectator)
{
    int next_identity = LIT_VIEW_PLAYER;

    if (spectator) {
        int chase_cs = cl.frame.ps.stats[STAT_CHASE];
        if (chase_cs >= cl.csr.playerskins &&
            chase_cs < cl.csr.playerskins + MAX_CLIENTS) {
            next_identity = chase_cs - cl.csr.playerskins;
        } else if (cl.frame.clientNum >= 0 &&
                   cl.frame.clientNum < MAX_CLIENTS &&
                   cl.frame.clientNum != cl.clientNum) {
            next_identity = cl.frame.clientNum;
        } else {
            next_identity = LIT_VIEW_FREE_OBSERVER;
        }
    }

    if (!lit.view_initialized) {
        lit.view_initialized = true;
        lit.view_identity = next_identity;
        lit.last_pickup_string = cl.frame.ps.stats[STAT_PICKUP_STRING];
        lit.world_rebase = true;
        lit.quad_rebase = true;
        return;
    }
    if (next_identity == lit.view_identity)
        return;

    int previous = lit.view_identity;
    lit.view_identity = next_identity;
    if (cl_it_reset_on_pov_change && cl_it_reset_on_pov_change->integer)
        lit_cancel_all();

    /* Even when timer reset is disabled, rebase all edge detectors.  Otherwise
     * the new POV's old pickup message/PVS would look like a fresh local take. */
    lit.last_pickup_string = cl.frame.ps.stats[STAT_PICKUP_STRING];
    lit.world_rebase = true;
    lit.quad_rebase = true;     /* the new POV's quad is not a pickup */
    for (int i = 0; i < lit.spawn_count; i++) {
        lit.spawns[i].visible_now = false;
        lit.spawns[i].was_visible = false;
        lit.spawns[i].taken_ms = 0;
        lit.spawns[i].mega_pending = false;
        lit.spawns[i].mega_pickup_ms = 0;
    }

    if (cl_it_debug && cl_it_debug->integer)
        Com_Printf("live timers: POV scope %d -> %d%s\n", previous,
                   next_identity,
                   cl_it_reset_on_pov_change &&
                   cl_it_reset_on_pov_change->integer ? "; timers reset" : "");
}

/* Detect a new local pickup by watching STAT_PICKUP_STRING.  The stat
 * holds the "you got X" configstring index for a few seconds after a
 * pickup, then clears to 0; a change to a new positive value is a fresh
 * pickup edge.  Identical back-to-back pickups with no intervening clear
 * are not re-detected (documented conservative limitation). */
static void lit_observe_own_pickup(void)
{
    if (!cl_it_auto_own || !cl_it_auto_own->integer)
        return;

    /* A dropped quad is a pickup of its own: its seconds jump even while
     * STAT_PICKUP_STRING still holds an identical earlier quad message. */
    if (lit.quad_ev_dropped) {
        int q = lit_quad_idx();
        float left_s;
        if (q >= 0 && it_show[q] && it_show[q]->integer &&
            lit_quad_claim(&left_s) == LIT_QUAD_DROPPED)
            lit_on_dropped_quad(q, left_s);
    }

    int str_stat = cl.frame.ps.stats[STAT_PICKUP_STRING];
    if (str_stat <= 0) {
        lit.last_pickup_string = 0;
        return;
    }
    if (str_stat == lit.last_pickup_string)
        return;
    lit.last_pickup_string = str_stat;

    const char *text = NULL;
    if (str_stat > 0 && str_stat < cl.csr.end)
        text = cl.configstrings[str_stat];
    int idx = lit_classify_text(text);
    if (idx >= 0)
        lit_on_own_pickup(idx);
}

/* Pickup inference of one client frame, in its required order: the quad
 * seconds first (they decide a quad pickup once per snapshot), then the
 * pickup message, then the per-instance PVS vanish. */
static void lit_observe_pickups(bool spectator)
{
    lit_track_quad();
    if (!spectator) {
        lit_observe_own_pickup();
        lit_observe_world();
        lit_update_pending_mega();
    } else {
        /* Consume no pickup edge and perform no proximity/PVS inference while
         * observing.  Rebase both detectors so joining the game cannot replay
         * a spectator-era pickup as the local player's own event. */
        lit.last_pickup_string = cl.frame.ps.stats[STAT_PICKUP_STRING];
        lit.world_rebase = true;
    }
}

void LiveIT_Frame(int msec)
{
    (void)msec;
    unsigned now = lit_now();

    /* Fix old-bad saved fallback intervals. Called every frame but it
     * early-returns once THIS target's cl_it_defaults_ver is >=1. A
     * per-process guard would be wrong: cl_it_defaults_ver and the per-item
     * interval cvars are CVAR_Q2PROXCFG_LOCAL (per baseq2/mod target), and a
     * runtime mod switch resets + reloads them, so the migration must be
     * re-evaluated for each target, not only the one active on the first frame. */
    lit_migrate_defaults();

    if (lit.match_rebase_pending) {
        if (!cl.frame.valid || cl.frame.number == lit.match_boundary_frame)
            return;
        lit.match_rebase_pending = false;
    }

    if (!cl_it || !cl_it->integer)
        return;
    if (cls.state != ca_active)
        return;
    if (cls.demo.playback)
        return;   /* demo has its own (pre-scan) timers; live stays out */

    bool spectator = lit_is_spectator();
    lit_handle_view_transition(spectator);
    if (lit.clock_paused) {
        lit.quad_rebase = true;
        return;  /* no pickup inference, expiry or warning sounds in timeout */
    }
    lit_observe_pickups(spectator);

    unsigned hold_ms = (cl_it_ready_hold_s ? (unsigned)Cvar_ClampValue(cl_it_ready_hold_s, 0, 60) : 5u) * 1000u;
    bool snd_master = cl_it_sound && cl_it_sound->integer &&
                      cl_it_sound_mode && cl_it_sound_mode->integer;
    bool rich = cl_it_sound_mode && cl_it_sound_mode->integer >= 2;

    for (int i = 0; i < LIT_MAX_TIMERS; i++) {
        lit_timer_t *t = &lit.timers[i];
        if (!t->active || !t->known)
            continue;
        int idx = t->item_idx;
        int snd_win = lit_snd_window(idx);
        bool item_snd = snd_master && it_snd[idx] && it_snd[idx]->integer;

        if (!t->ready) {
            unsigned rem = (t->due_ms > now) ? (t->due_ms - now) : 0;
            int rem_s = (int)((rem + 999) / 1000u);   /* ceil seconds */

            /* enter the sound window: one "soon" cue (item voice in rich mode) */
            if (!t->warned && rem_s <= snd_win) {
                t->warned = true;
                if (item_snd) {
                    qhandle_t sfx = (rich && lit.sfx_item[idx]) ? lit.sfx_item[idx]
                                                               : lit.sfx_soon;
                    lit_play(sfx ? sfx : lit.sfx_warn);
                }
            }
            /* per-second countdown ticks inside the window */
            if (item_snd && cl_it_sound_countdown && cl_it_sound_countdown->integer &&
                rem_s >= 1 && rem_s <= snd_win && rem_s != t->last_tick_s) {
                t->last_tick_s = rem_s;
                if (rem_s < LIT_SFX_NUM_MAX)
                    lit_play(lit.sfx_num[rem_s]);
            }
            if (now >= t->due_ms) {
                t->ready = true;
                t->ready_until_ms = now + hold_ms;
                if (!t->up_played && item_snd &&
                    cl_it_sound_up && cl_it_sound_up->integer) {
                    t->up_played = true;
                    lit_play(lit.sfx_up ? lit.sfx_up : lit.sfx_warn);
                }
            }
        } else {
            if (now >= t->ready_until_ms)
                memset(t, 0, sizeof(*t));
        }
    }
}

/* ---- HUD strip ---------------------------------------------------------- */

#define LIT_HUD_BASE_W   48
#define LIT_HUD_BASE_H   18
#define LIT_CHAR_W       8
#define LIT_CHAR_H       8
#define LIT_BORDER_L     4    /* thick left wall (2x the old 2px accent bar)  */
#define LIT_BORDER_T     1    /* thin top/right/bottom outline (1/2 the old)  */

static const uint8_t lit_cat_rgb[LIT_CAT_COUNT][3] = {
    { 0xff, 0xd7, 0x00 },   /* armor   -> gold   */
    { 0x22, 0xff, 0x44 },   /* health  -> green  */
    { 0xcc, 0x44, 0xff },   /* powerup -> purple */
    { 0xff, 0x88, 0x00 },   /* weapon  -> orange */
    { 0xaa, 0xaa, 0xaa },   /* misc    -> grey   */
};

/* Per-item natural default accent color (the item's own colour, so Red Armor
 * is red, not category-gold). Falls back to the category color for ids not
 * listed. This is the "Default"/«По умолчанию» value of cl_it_<id>_color. */
static void lit_default_rgb(int idx, uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const struct { const char *id; uint8_t r, g, b; } tbl[] = {
        { "ga",   0x44, 0xdd, 0x44 },   /* green armor  */
        { "ya",   0xff, 0xdd, 0x33 },   /* yellow armor */
        { "ra",   0xff, 0x33, 0x33 },   /* red armor    */
        { "pws",  0x33, 0xdd, 0xaa },   /* power screen */
        { "pwh",  0x33, 0xaa, 0xff },   /* power shield */
        { "mh",   0x33, 0xbb, 0xff },   /* mega (blue box) */
        { "quad", 0x44, 0x77, 0xff },   /* quad = blue  */
        { "inv",  0xdd, 0x44, 0xff },   /* pentagram    */
        { "rl",   0xff, 0x77, 0x33 },   /* rocket       */
        { "rail", 0x33, 0xcc, 0xcc },   /* rail = teal  */
        { "bfg",  0x66, 0xff, 0x33 },   /* bfg = green  */
        { "gl",   0xcc, 0xaa, 0x33 },
        { "hb",   0xff, 0xcc, 0x33 },
        { "cg",   0xff, 0x66, 0x44 },
        { "sg",   0xbb, 0xaa, 0x66 },
        { "ssg",  0xcc, 0x88, 0x44 },
        { "mg",   0x99, 0xaa, 0x55 },
        { "hg",   0x88, 0xbb, 0x44 },
        { "sil",  0xaa, 0xaa, 0xaa },
        { "reb",  0x44, 0x99, 0xff },
        { "env",  0xaa, 0xcc, 0x44 },
        { "adr",  0xff, 0x55, 0x77 },
        { "band", 0xcc, 0xaa, 0x66 },
        { "pack", 0xbb, 0x99, 0x55 },
    };
    for (int i = 0; i < (int)q_countof(tbl); i++) {
        if (!strcmp(tbl[i].id, lit_items[idx].id)) {
            *r = tbl[i].r; *g = tbl[i].g; *b = tbl[i].b;
            return;
        }
    }
    int ci = (int)lit_items[idx].cat;   /* fallback: category color */
    if (ci < 0 || ci >= LIT_CAT_COUNT) ci = LIT_CAT_MISC;
    *r = lit_cat_rgb[ci][0]; *g = lit_cat_rgb[ci][1]; *b = lit_cat_rgb[ci][2];
}

static unsigned lit_timer_remaining(const lit_timer_t *t, unsigned now)
{
    if (!t->known)
        return 0xffffffffu;
    return (t->due_ms > now) ? (t->due_ms - now) : 0;
}

#define LIT_BLINK_MAX_HZ  5.0f

/* Progress through a timer's warning window: 0 at the window edge, 1 at ready;
 * -1 when the timer is outside its window (or has no known interval). Shared by
 * the blink / icon-pulse / running-lights effects. */
static float lit_warn_progress(const lit_timer_t *t, int item_idx, unsigned now)
{
    (void)item_idx;
    if (t->ready)
        return 1.0f;
    if (!t->known)
        return -1.0f;
    /* Effects span the GLOBAL warning window cl_it_warn_s (what the player sets),
     * not the small per-item sound window — so cl_it_warn=10 gives a full 10 s
     * ramp instead of a 2-3 s flash. 0 at the window edge (subtle), 1 at
     * respawn (max). */
    int win = cl_it_warn_s ? (int)Cvar_ClampValue(cl_it_warn_s, 1, 600) : 10;
    unsigned win_ms = (unsigned)win * 1000u;
    unsigned rem = (t->due_ms > now) ? (t->due_ms - now) : 0;
    if (rem > win_ms)
        return -1.0f;
    float f = (float)(win_ms - rem) / (float)win_ms;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

/* Phase-continuous frequency/speed sweep: the ANALYTIC integral, over the
 * elapsed window time e (seconds), of a rate that ramps linearly r0 -> r1 across
 * [0, win_s] and then holds r1. Returns accumulated cycles (for a pulse) or
 * pixels (for the runner).
 *
 * Why not the obvious `now % period`: that samples a swept oscillator with an
 * integer period recomputed every frame. Where the frequency changes fastest
 * (the window EDGE), the period drops several integers per frame and `now%period`
 * teleports the phase — frantic, un-followable flicker at the start that calms
 * toward respawn (where the frequency is stable). The integral below has a
 * continuous phase no matter how fast the rate sweeps, so the pulse/run visibly
 * accelerates from slow-at-edge to fast-at-respawn as intended. */
static float lit_chirp(float e, float win_s, float r0, float r1)
{
    if (win_s < 0.001f) win_s = 1.0f;
    if (e < 0.0f) e = 0.0f;
    if (e <= win_s)
        return r0 * e + (r1 - r0) * (e * e) / (2.0f * win_s);
    return (r0 + r1) * 0.5f * win_s + r1 * (e - win_s);   /* hold r1 past the window */
}

/* Fake bloom: a few expanding 1px outlines just outside the rect, fading out,
 * to give the border a soft glow (stronger `a` = brighter glow). */
static void lit_draw_glow(int cx, int y0, int w, int h,
                          uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (!a)
        return;
    for (int e = 1; e <= 3; e++) {
        uint8_t ea = (uint8_t)((int)a * (4 - e) / 4);
        if (!ea) continue;
        uint32_t c = MakeColor(r, g, b, ea);
        R_DrawFill32(cx - e,         y0 - e,         w + 2 * e, 1,         c); /* top */
        R_DrawFill32(cx - e,         y0 + h + e - 1, w + 2 * e, 1,         c); /* bottom */
        R_DrawFill32(cx - e,         y0 - e,         1,         h + 2 * e, c); /* left */
        R_DrawFill32(cx + w + e - 1, y0 - e,         1,         h + 2 * e, c); /* right */
    }
}

/* Map a clockwise perimeter distance d (from the top-left corner) of a w×h rect
 * at (cx,y0) to a screen point. */
static void lit_perim_point(int cx, int y0, int w, int h, float d, int *px, int *py)
{
    float per = 2.0f * (float)(w + h);
    d = fmodf(d, per);
    if (d < 0) d += per;
    if (d < w)                { *px = cx + (int)d;                     *py = y0; }
    else if (d < w + h)       { *px = cx + w - 1;                      *py = y0 + (int)(d - w); }
    else if (d < 2 * w + h)   { *px = cx + w - 1 - (int)(d - (w + h)); *py = y0 + h - 1; }
    else                      { *px = cx;                             *py = y0 + h - 1 - (int)(d - (2 * w + h)); }
}

/* Map a catalog category to one of the 4 split-HUD groups. Health folds into
 * the "misc" group (the PO abolished a separate health HUD/section). */
static int lit_cat_group(lit_cat_t c)
{
    switch (c) {
    case LIT_CAT_ARMOR:   return 0;
    case LIT_CAT_POWERUP: return 1;
    case LIT_CAT_WEAPON:  return 2;
    default:              return 3;   /* health + misc */
    }
}

/* Collect drawable timer indices (group < 0 = all; else only that split
 * group). Returns count. */
static int lit_collect(int group, int *order)
{
    unsigned now = lit_now();
    bool show_all = cl_it_hud_show_all && cl_it_hud_show_all->integer;
    int n = 0;
    for (int i = 0; i < LIT_MAX_TIMERS; i++) {
        const lit_timer_t *t = &lit.timers[i];
        if (!t->active)
            continue;
        int idx = t->item_idx;
        if (!it_hud[idx] || !it_hud[idx]->integer)
            continue;   /* per-item HUD display disabled */
        if (!t->known && !(cl_it_unknown_policy && cl_it_unknown_policy->integer))
            continue;
        if (group >= 0 && lit_cat_group(lit_items[idx].cat) != group)
            continue;
        /* HUD show-window: hide a running timer until it is within the item's
         * HUD window, unless cl_it_hud_show_all is on (ready/unknown always
         * show). */
        if (!show_all && t->known && !t->ready) {
            unsigned rem = (t->due_ms > now) ? (t->due_ms - now) : 0;
            int rem_s = (int)((rem + 999) / 1000u);
            if (rem_s > lit_hud_window(idx))
                continue;
        }
        order[n++] = i;
    }
    return n;
}

/* Sort by remaining (imminent first) to pick survivors under the cap, then
 * re-sort survivors by a stable identity key (item, ordinal, spawn) so cells
 * never swap screen slots. Returns the capped count. */
static int lit_sort_cap(int *order, int n, unsigned now)
{
    for (int a = 1; a < n; a++) {
        int key = order[a];
        unsigned ka = lit_timer_remaining(&lit.timers[key], now);
        int b = a - 1;
        while (b >= 0 && lit_timer_remaining(&lit.timers[order[b]], now) > ka) {
            order[b + 1] = order[b];
            b--;
        }
        order[b + 1] = key;
    }
    int maxcells = cl_it_hud_max ? cl_it_hud_max->integer : 8;
    if (maxcells < 1) maxcells = 1;
    if (maxcells > LIT_MAX_TIMERS) maxcells = LIT_MAX_TIMERS;
    if (n > maxcells) n = maxcells;
    for (int a = 1; a < n; a++) {
        int key = order[a];
        const lit_timer_t *tk = &lit.timers[key];
        int b = a - 1;
        while (b >= 0) {
            const lit_timer_t *tb = &lit.timers[order[b]];
            bool after = (tb->item_idx < tk->item_idx) ||
                (tb->item_idx == tk->item_idx && tb->ordinal < tk->ordinal) ||
                (tb->item_idx == tk->item_idx && tb->ordinal == tk->ordinal &&
                 tb->spawn_idx <= tk->spawn_idx);
            if (after)
                break;
            order[b + 1] = order[b];
            b--;
        }
        order[b + 1] = key;
    }
    return n;
}

int LiveIT_ModColumnWidth(int width, int height)
{
    q2px_modcfg_target_t mod;
    if (!Q2PROX_ModCfgTargetFromGameDir(cl.gamedir, &mod))
        return 0;

    /* Leftmost xr fields in the top-right statusbar: Frags/Rank/Time in
     * OpenFFA, score and Timeout in both TDM versions. */
    int column;
    switch (mod) {
    case Q2PX_MODCFG_TARGET_OPENFFA:   column = 44; break;
    case Q2PX_MODCFG_TARGET_OPENTDM:
    case Q2PX_MODCFG_TARGET_OPENTDM_X: column = 58; break;
    default: return 0;
    }
    return (int)ceilf(column * ModUI_FittedHudScale(width, height));
}

// All timer labels are short ASCII strings. Keep the existing fixed cells,
// colors and per-strip layout even when the user selects a proportional font.
static void lit_draw_text(int x, int y, const char *s, int font)
{
    if (!timer_font || timer_font->integer<1 || timer_font->integer>3) {
        R_DrawString(x, y, 0, MAX_STRING_CHARS, s, font);
        return;
    }
    for (; *s; s++, x+=LIT_CHAR_W)
        IFaceFont_DrawRoleByte(CUSTOM_FONT_TIMERS,x,y,(byte)*s,LIT_CHAR_W,LIT_CHAR_H,font);
}

/* Return the occupied height so the next automatic group stacks below it. */
static int lit_draw_strip(const int *order, int n, int x_req, int y_start,
                          int hud_width, int hud_height, int font_pic, unsigned now)
{
    if (n <= 0)
        return 0;

    float sc = cl_it_hud_scale ? Cvar_ClampValue(cl_it_hud_scale, 0.3f, 4.0f) : 1.0f;
    int cell_w = (int)(LIT_HUD_BASE_W * sc + 0.5f);
    int cell_h = (int)(LIT_HUD_BASE_H * sc + 0.5f);
    if (cell_h < LIT_CHAR_H + 2) cell_h = LIT_CHAR_H + 2;
    int gap = (int)(2 * sc + 0.5f);
    if (gap < 1) gap = 1;

    bool labels  = cl_it_hud_labels && cl_it_hud_labels->integer;
    /* label row = glyph height + 3px bottom padding so the abbreviation is not
     * jammed against the bottom border (a 1px border can't be drawn thinner). */
    int  label_h = labels ? (LIT_CHAR_H + 3) : 0;
    int  total_h = cell_h + label_h;

    int inset = x_req < 0 ? LiveIT_ModColumnWidth(hud_width, hud_height) : 0;
    int right = hud_width - inset - 8;
    int columns = inset ? Q_clip((right + gap) / (cell_w + gap), 1, n) : n;
    int rows = (n + columns - 1) / columns;
    int strip_w = columns * cell_w + (columns - 1) * gap;
    int strip_h = rows * total_h + (rows - 1) * gap;
    int x0 = x_req;
    if (x0 < 0) x0 = right - strip_w;
    if (x0 > hud_width - strip_w) x0 = hud_width - strip_w;
    if (x0 < 0) x0 = 0;
    y_start = max(0, min(y_start, hud_height - strip_h));
    if (!cl_it_hud_split || !cl_it_hud_split->integer)
        AH_Position(AH_TIMERS,hud_width,hud_height,strip_w,strip_h,&x0,&y_start);
    AH_FitTimerStrip(hud_width,hud_height,strip_w,strip_h,&x0,&y_start);

    float alpha = cl_it_hud_alpha ? Cvar_ClampValue(cl_it_hud_alpha, 0, 1) : 1.0f;
    uint8_t a8 = (uint8_t)(alpha * 255.0f + 0.5f);
    bool show_ord = !cl_it_ordinals || cl_it_ordinals->integer;

    for (int k = 0; k < n; k++) {
        const lit_timer_t *t = &lit.timers[order[k]];
        int item_idx = t->item_idx;
        int cx = x0 + (k % columns) * (cell_w + gap);
        int y0 = y_start + (k / columns) * (total_h + gap);
        if (a8) AH_PickText((vrect_t){cx,y0,cell_w,total_h},true);

        /* accent color: explicit cl_it_<id>_color if set, else the item's
         * natural default color (Red Armor = red, etc.) */
        uint8_t br, bg, bb;
        lit_default_rgb(item_idx, &br, &bg, &bb);
        if (it_color[item_idx])
            lit_parse_color(it_color[item_idx]->string, &br, &bg, &bb);

        /* warning-window progress (0 at edge .. 1 at ready; -1 if not in the
         * window) drives the effect INTENSITY; the elapsed window time e drives
         * the phase-continuous pulse/run SPEED (both accelerate to respawn). */
        float frac = lit_warn_progress(t, item_idx, now);
        float win_s = 10.0f, e = 0.0f, pulse = 1.0f;
        if (frac >= 0.0f) {
            win_s = cl_it_warn_s ? Cvar_ClampValue(cl_it_warn_s, 1, 600) : 10.0f;
            /* elapsed since the window opened; valid in-window AND during GO */
            long long el = (long long)now - (long long)t->due_ms
                         + (long long)(win_s * 1000.0f);
            e = el > 0 ? (float)el / 1000.0f : 0.0f;
            float cyc = lit_chirp(e, win_s, 1.0f, LIT_BLINK_MAX_HZ);   /* cycles */
            pulse = 0.5f + 0.5f * cosf(cyc * 6.2831853f);
        }

        /* (a) border blink — dimmer-style cosine pulse. INTENSITY grows with
         * proximity: barely there at the window edge, prominent at respawn (the
         * pulse depth scales with frac), and it also speeds up (1 -> 5 Hz). Plus
         * a bloom glow that grows with the pulse depth. */
        float blink_f = 1.0f;
        if (cl_it_hud_blink && cl_it_hud_blink->integer && frac >= 0.0f) {
            float amp = 0.05f + 0.33f * frac;   /* subtle -> strong (max ~0.38) */
            blink_f = 1.0f - amp * (1.0f - pulse);
        }

        /* background */
        R_DrawFill32(cx, y0, cell_w, total_h,
                     MakeColor(16, 20, 26, (uint8_t)(a8 * 0.82f)));

        /* bloom glow behind the border, strongest when the border is dimmest */
        if (cl_it_hud_blink && cl_it_hud_blink->integer && frac >= 0.0f) {
            uint8_t ga = (uint8_t)(a8 * (1.0f - blink_f) * 0.7f + 0.5f);
            lit_draw_glow(cx, y0, cell_w, total_h, br, bg, bb, ga);
        }

        /* full colored contour: thick left wall + thin top/right/bottom outline
         * in the item color (border alpha modulated by the blink pulse). */
        uint32_t bc = MakeColor(br, bg, bb, (uint8_t)(a8 * blink_f + 0.5f));
        R_DrawFill32(cx, y0, LIT_BORDER_L, total_h, bc);                 /* left  */
        R_DrawFill32(cx, y0, cell_w, LIT_BORDER_T, bc);                  /* top   */
        R_DrawFill32(cx, y0 + total_h - LIT_BORDER_T, cell_w, LIT_BORDER_T, bc); /* bottom */
        R_DrawFill32(cx + cell_w - LIT_BORDER_T, y0, LIT_BORDER_T, total_h, bc); /* right */

        /* (c) running lights — a comet of blocks marching clockwise around the
         * border. Both the SPEED and the BRIGHTNESS grow with proximity: a dim,
         * slow crawl at the window edge, a bright, quick run at respawn. Speed is
         * capped so the head never aliases (wagon-wheel) into looking static. */
        if (cl_it_hud_border_run && cl_it_hud_border_run->integer && frac >= 0.0f) {
            float per = 2.0f * (float)(cell_w + total_h);
            /* phase-continuous position: integral of a 50 -> 300 px/s sweep */
            float head = fmodf(lit_chirp(e, win_s, 50.0f, 300.0f), per);
            if (head < 0.0f) head += per;
            float bright = 0.30f + 0.70f * frac;             /* dim -> bright */
            for (int seg = 0; seg < 4; seg++) {              /* head + trail */
                int px, py;
                lit_perim_point(cx, y0, cell_w, total_h, head - seg * 5.0f, &px, &py);
                uint8_t ra = (uint8_t)(a8 * bright * (4 - seg) / 5.0f);
                R_DrawFill32(px - 1, py - 1, 3, 3, MakeColor(255, 255, 255, ra));
            }
        }

        /* (b) icon pulse+bloom (independent): the icon alpha pulses and a
         * colored haze/glow behind it grows as it dims. */
        float icon_f = 1.0f;
        if (cl_it_hud_icon_pulse && cl_it_hud_icon_pulse->integer && frac >= 0.0f) {
            float amp = 0.02f + 0.13f * frac;   /* very subtle -> mild (max ~0.15) */
            icon_f = 1.0f - amp * (1.0f - pulse);
        }

        /* item icon in the top-left (square, aspect-preserved) */
        qhandle_t icon = lit.icon[item_idx];
        if (icon) {
            int box_x = cx + LIT_BORDER_L + 1;   /* past the thick left wall */
            int box_y = y0 + 2;
            int box_w = cell_w / 2 - (LIT_BORDER_L + 1);
            int box_h = cell_h - 4;
            int side  = box_h < box_w ? box_h : box_w;
            if (side > 0) {
                int ix = box_x + (box_w - side) / 2;
                int iy = box_y + (box_h - side) / 2;
                if (icon_f < 1.0f) {
                    uint8_t ha = (uint8_t)(a8 * (1.0f - icon_f) * 0.6f + 0.5f);
                    if (ha) {
                        R_DrawFill32(ix - 2, iy - 2, side + 4, side + 4,
                                     MakeColor(br, bg, bb, ha));
                        lit_draw_glow(ix - 1, iy - 1, side + 2, side + 2, br, bg, bb, ha);
                    }
                }
                /* Reset the draw color to white FIRST: R_DrawStretchPic tints
                 * the pic with the current color, and the previous cell's
                 * countdown/label R_SetColor is still active — without this the
                 * icon inherits that color (e.g. a red-armor icon rendered
                 * green next to a "GO" cell). */
                R_ClearColor();
                R_SetAlpha(alpha * icon_f);
                R_DrawStretchPic(ix, iy, side, side, icon);
                R_SetAlpha(1.0f);
            }
        }

        /* content left edge / left-half width, inset past the borders */
        int in_l = cx + LIT_BORDER_L + 1;
        int lhw  = cell_w / 2 - LIT_BORDER_L - 1;

        /* BSP ordinal digit at the icon corner (inside the borders) */
        if (show_ord && t->ordinal > 0 && lit.type_spawn_count[item_idx] > 1) {
            char od[8];
            Q_snprintf(od, sizeof(od), "%d", t->ordinal);
            R_SetColor(MakeColor(255, 255, 255, a8));
            lit_draw_text(in_l, y0 + LIT_BORDER_T + 1, od, font_pic);
        }

        /* optional short EN abbreviation, centered in the left content half */
        if (labels && lit_items[item_idx].abbr[0]) {
            const char *ab = lit_items[item_idx].abbr;
            int aw = (int)strlen(ab) * LIT_CHAR_W;
            int ax = in_l + (lhw - aw) / 2;
            if (ax < in_l) ax = in_l;
            R_SetColor(MakeColor(180, 200, 220, a8));
            lit_draw_text(ax, y0 + cell_h, ab, font_pic);
        }

        /* countdown / state text in the right half of the icon row */
        char label[16];
        uint32_t col;
        if (!t->known) {
            Q_strlcpy(label, "?", sizeof(label));
            col = MakeColor(255, 210, 60, a8);
        } else if (t->ready) {
            Q_strlcpy(label, "GO", sizeof(label));
            col = MakeColor(100, 255, 140, a8);
        } else {
            unsigned rem = (t->due_ms > now) ? (t->due_ms - now) : 0;
            int rem_s = (int)((rem + 999) / 1000u);
            Q_snprintf(label, sizeof(label), "%d", rem_s);
            /* red inside the per-item sound/critical window */
            col = (rem_s <= lit_snd_window(item_idx)) ? MakeColor(255, 90, 70, a8)
                                                      : MakeColor(230, 235, 245, a8);
        }
        int text_x = cx + cell_w / 2;
        int text_w = cell_w / 2 - LIT_BORDER_T;   /* inset from the right wall */
        int tw_px  = (int)strlen(label) * LIT_CHAR_W;
        int lx = text_x + (text_w - tw_px) / 2;
        int ly = y0 + (cell_h - LIT_CHAR_H) / 2;
        R_SetColor(col);
        lit_draw_text(lx, ly, label, font_pic);
    }
    return strip_h;
}

void LiveIT_DrawHUD(int hud_width, int hud_height, int font_pic)
{
    if (!cl_it || !cl_it->integer)
        return;
    if (!cl_it_hud || !cl_it_hud->integer)
        return;
    if (cls.state != ca_active || cls.demo.playback)
        return;

    unsigned now = lit_now();
    int order[LIT_MAX_TIMERS];

    if (cl_it_hud_split && cl_it_hud_split->integer) {
        /* Four per-class strips (armor / powerups / weapons / misc). Each has
         * its own X/Y or -1 = auto. Auto strips stack top-down in group order;
         * an empty group is skipped so the ones below shift up. Strips with
         * explicit coordinates are independent and don't affect the stack. */
        cvar_t *group_x[4] = { cl_it_hud_armor_x, cl_it_hud_pow_x, cl_it_hud_wpn_x, cl_it_hud_misc_x };
        cvar_t *group_y[4] = { cl_it_hud_armor_y, cl_it_hud_pow_y, cl_it_hud_wpn_y, cl_it_hud_misc_y };
        int auto_y = LIT_HUD_AUTO_Y;
        for (int g = 0; g < 4; g++) {
            int n = lit_collect(g, order);
            if (!n)
                continue;
            n = lit_sort_cap(order, n, now);
            int gxv = group_x[g] ? group_x[g]->integer : -1;
            int gyv = group_y[g] ? group_y[g]->integer : -1;
            int y = (gyv < 0) ? auto_y : gyv;
            int h = lit_draw_strip(order, n, gxv, y, hud_width, hud_height, font_pic, now);
            if (gyv < 0)
                auto_y += h + 2;
        }
    } else {
        int n = lit_collect(-1, order);
        if (n) {
            n = lit_sort_cap(order, n, now);
            int x = cl_it_hud_x ? cl_it_hud_x->integer : -1;
            int y = cl_it_hud_y ? cl_it_hud_y->integer : -1;
            if (y < 0) y = LIT_HUD_AUTO_Y;
            lit_draw_strip(order, n, x, y, hud_width, hud_height, font_pic, now);
        }
    }

    R_ClearColor();
    R_SetAlpha(1.0f);
}

void LiveIT_DrawHUDInMenu(int hud_width, int hud_height, int font_pic)
{
    if (!cl_it_hud_in_menu || !cl_it_hud_in_menu->integer)
        return;
    if (!(cls.key_dest & KEY_MENU))
        return;
    LiveIT_DrawHUD(hud_width, hud_height, font_pic);
}
