/*
 * opentdm_team_hud.c — Q2PRO-X passive OpenTDM Team HUD
 *
 * Passive same-team helper HUD for OpenTDM matches.
 *
 * Strictly client-only. Strictly passive. Consumes only:
 *   - cl.clientinfo[]          (existing client info / skins)
 *   - cl_entities[].current    (already-received entity state)
 *   - cl.frame.ps.stats[]      (already-received playerstate stats)
 *   - cl.configstrings[]       (already-received configstrings)
 *   - PRINT_CHAT say_team lines (already-visible team chat, optionally
 *                                 mirrored into the HUD as last-message)
 *   - cl.gamedir               (used for OpenTDM detection)
 *
 * Does NOT auto-issue commands, swallow output, or inject stuffcmds.
 * If a piece of teammate state hasn't already arrived over ordinary Q2
 * channels, the HUD marks it unknown rather than fabricating it.
 *
 * Interaction model mirrors LAGHAX HUD: draggable, global saved X/Y,
 * optional pillarbox workspace, own alpha independent of scr_alpha,
 * OLED UI-alpha compatible. See opentdm_team_hud.h for the public API.
 */

#include "client.h"
#include "arena_hud.h"
#include "opentdm_team_hud.h"
#include "opentdm_roster.h"
#include "ping_adaptation_core.h"   /* shared OpenTDM spectator-string grammar */
#include "laghax.h"          /* SCR_OledGetUiAlpha indirection via screen.h */
#include "scr_oled.h"
#include "interface_font.h"  /* Q2PRO-X 2026-04-28: cl_hud_font_mode trusted-header gate */

/* Q2PRO-X 2026-04-28 typography Phase 3 closeout: trusted local
 * chrome (title, column headers, "(no teammates)" empty state,
 * internally-formatted numeric stats) goes through Iskra when
 * `cl_hud_font_mode == 1`.  Player names (configstring-derived),
 * weapon strings (configstring-derived) and last-message chat
 * stay byte-exact on the legacy R_DrawString path so server-
 * supplied bytes are never silently rerendered. */
static int oth_draw_chrome(int x, int y, int flags, size_t len,
                           const char *s, int font_pic)
{
    if (IFaceFont_HudEnabled())
        return IFaceFont_DrawHudString(x, y, flags, len, s, font_pic);
    return R_DrawString(x, y, flags, len, s, font_pic);
}

/* =========================================================================
 *  OpenTDM protocol constants
 *
 *  OpenTDM publishes same-team ID-view through a well-known stat slot and
 *  a configstring whose index is the stat's value. The exact constants
 *  below mirror OpenTDM public builds; if a custom fork uses different
 *  slots, these #defines are the only place to adjust.
 *
 *  STAT_ID_VIEW_INDEX:
 *      the stat whose value is a full configstring index (not an offset).
 *      When the server wants to show us teammate H/A/P, it sets
 *      ps.stats[STAT_ID_VIEW_INDEX] = <cs_index>, where the configstring
 *      at that index is the ID-view string.
 *
 *  Runtime configstring indices:
 *      in Q2PRO/Q2PRO-X the active protocol may remap configstring bands,
 *      so OpenTDM-specific configstrings must be derived from
 *      cl.csr.general at runtime instead of using raw compile-time
 *      CS_GENERAL offsets.
 * ========================================================================= */

#define OTH_STAT_FIRST_TEAM_NAME_INDEX      18
#define OTH_STAT_SECOND_TEAM_NAME_INDEX     19
#define OTH_STAT_FIRST_TEAM_STATUS_INDEX    20
#define OTH_STAT_SECOND_TEAM_STATUS_INDEX   21
#define OTH_STAT_GAME_STATUS_STRING_INDEX   26
#define STAT_ID_VIEW_INDEX                  27

static inline int oth_cs_tdm_team_a_name(void)
{
    return cl.csr.general + 0;
}

static inline int oth_cs_tdm_team_b_name(void)
{
    return cl.csr.general + 1;
}

static inline int oth_cs_tdm_team_a_status(void)
{
    return cl.csr.general + 2;
}

static inline int oth_cs_tdm_team_b_status(void)
{
    return cl.csr.general + 3;
}

static inline int oth_cs_tdm_game_status(void)
{
    return cl.csr.general + 6;
}

static inline int oth_cs_tdm_id_view(void)
{
    return cl.csr.general + 7;
}

static inline int oth_cs_tdm_spectator_strings(void)
{
    return cl.csr.general + MAX_CLIENTS;
}

/* =========================================================================
 *  Cvars
 * ========================================================================= */

static cvar_t *cl_opentdm_team_hud;
static cvar_t *cl_opentdm_team_hud_alpha;
static cvar_t *cl_opentdm_team_hud_scale;
static cvar_t *cl_opentdm_team_hud_width;
static cvar_t *cl_opentdm_team_hud_pillarbox_workspace;
static cvar_t *cl_opentdm_team_hud_x;
static cvar_t *cl_opentdm_team_hud_y;
static cvar_t *cl_opentdm_team_hud_show_weapon;
static cvar_t *cl_opentdm_team_hud_show_powerarmor;
static cvar_t *cl_opentdm_team_hud_show_freshness;
static cvar_t *cl_opentdm_team_hud_fresh_sec;
static cvar_t *cl_opentdm_team_hud_stale_sec;
static cvar_t *cl_opentdm_team_hud_show_teamchat;

#define OTH_POS_UNSET       -1

/* =========================================================================
 *  Runtime state
 * ========================================================================= */

typedef enum {
    OTH_WEAPON_UNKNOWN = 0,
    OTH_WEAPON_BLASTER,
    OTH_WEAPON_SHOTGUN,
    OTH_WEAPON_SSHOTGUN,
    OTH_WEAPON_MACHINEGUN,
    OTH_WEAPON_CHAINGUN,
    OTH_WEAPON_GRENADES,
    OTH_WEAPON_GRENADE_LAUNCHER,
    OTH_WEAPON_HYPERBLASTER,
    OTH_WEAPON_ROCKET_LAUNCHER,
    OTH_WEAPON_RAILGUN,
    OTH_WEAPON_BFG,
    OTH_WEAPON__COUNT
} oth_weapon_t;

typedef struct {
    bool        valid;              /* any observation recorded */
    int         client_slot;        /* 0..MAX_CLIENTS-1 */
    char        name[MAX_CLIENT_NAME];

    int         hp;
    int         armor;
    int         pa_cells;
    bool        have_hap;           /* ever received ID-view update */
    bool        have_pa;            /* last ID-view explicitly reported PA */

    oth_weapon_t weapon;
    bool        have_weapon;
    char        last_team_msg[64];
    bool        have_team_msg;
    unsigned    last_team_msg_ms;

    unsigned    last_hap_ms;
    unsigned    last_weapon_ms;
} oth_cache_t;

static oth_cache_t  oth_cache[MAX_CLIENTS];
/* Local font handle — registered once at init so we don't depend on the
 * screen.c file-static `scr.font_pic`. "conchars" is the stock Q2 HUD
 * font name; this is exactly what screen.c itself resolves. */
/* Local copy of oth_scale_color_alpha (static in screen.c). Scales the
 * alpha channel of an RGBA color by a float factor and clamps [0..255]. */
static inline uint32_t oth_scale_color_alpha(uint32_t color, float scale)
{
    color_t c = { .u32 = color };
    float a = (float)c.u8[3] * scale;
    if (a < 0.0f)   a = 0.0f;
    if (a > 255.0f) a = 255.0f;
    c.u8[3] = (byte)(a + 0.5f);
    return c.u32;
}

/* Edit-mode / drag state (mirrors the LAGHAX model). */
static bool     oth_edit_active;
static bool     oth_dragging;
static int      oth_drag_ox, oth_drag_oy;       /* widget origin at drag start */
static int      oth_drag_mx, oth_drag_my;       /* raw mouse at drag start */

static int      oth_mouse_win_x, oth_mouse_win_y;

/* Cached last-drawn widget rectangle in raw window pixels, for hit-tests. */
static int      oth_draw_rect_x, oth_draw_rect_y, oth_draw_rect_w, oth_draw_rect_h;
static bool     oth_cfg_rect_valid;
static int      oth_cfg_rect_x, oth_cfg_rect_y, oth_cfg_rect_w, oth_cfg_rect_h;

/* =========================================================================
 *  Small utility helpers
 * ========================================================================= */

static inline bool oth_master_enabled(void)
{
    return cl_opentdm_team_hud && cl_opentdm_team_hud->integer > 0;
}

static void oth_prepare_cache_slot(oth_cache_t *c, int client_slot, const char *name)
{
    if (Q_stricmp(c->name, name)) {
        c->have_hap = false;
        c->have_pa = false;
        c->have_weapon = false;
        c->have_team_msg = false;
        c->last_hap_ms = 0;
        c->last_weapon_ms = 0;
        c->last_team_msg_ms = 0;
        c->hp = 0;
        c->armor = 0;
        c->pa_cells = 0;
        c->weapon = OTH_WEAPON_UNKNOWN;
        c->last_team_msg[0] = '\0';
    }

    c->client_slot = client_slot;
    Q_strlcpy(c->name, name, sizeof(c->name));
}

static bool oth_point_in_rect(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

static void oth_draw_gear_button(int x, int y, int w, int h, uint32_t bg, uint32_t fg)
{
    int size = min(w, h) - 4;
    if (size < 7)
        size = min(w, h) - 2;
    if (size < 5)
        return;

    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = max(1, size / 5);
    int core = max(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;

    R_DrawFill32(x, y, w, h, bg);
    R_DrawFill32(cx, gy, core, tooth, fg);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, fg);
    R_DrawFill32(gx, cy, tooth, core, fg);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, fg);
    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, fg);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, fg);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, fg);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, fg);
    R_DrawFill32(cx, cy, core, core, fg);
}

static inline int oth_local_slot(void)
{
    return cl.frame.clientNum;
}

/* Q2PRO-X 1.5: exported for the Ping adaptation roster adapter.  Kept as a
 * thin forwarder so this file remains the single owner of the local-slot
 * definition. */
int OTH_LocalSlot(void)
{
    return oth_local_slot();
}

float OTH_GetScale(void)
{
    float s = cl_opentdm_team_hud_scale ? cl_opentdm_team_hud_scale->value : 1.0f;
    if (s < 0.5f) s = 0.5f;
    if (s > 2.0f) s = 2.0f;
    return 1.0f / s;
}

static inline bool oth_connected_in_game(void)
{
    return cls.state == ca_active
        && cl.frame.valid
        && cl.maxclients > 0;
}

/* Narrow, self-contained skin-team classifier. Deliberately does NOT
 * share state with vis_items.c — the passive HUD must work even when
 * the vis-items team mode is off.
 *
 * OpenTDM commonly exposes team-relative skins to the client through
 * CS_PLAYERSKINS. Public/default configs often use:
 *   TEAM_A -> male/grunt
 *   TEAM_B -> female/athena
 * so we recognize those explicitly in addition to red/blue/teamN tags.
 */
static bool oth_parse_team_label_for_slot(int slot, char *out, size_t out_size)
{
    int team_a_cs, team_b_cs;

    if (slot < 0 || slot >= cl.maxclients || out_size < 2)
        return false;

    int cs = oth_cs_tdm_spectator_strings() + slot;
    if (cs < 0 || cs >= MAX_CONFIGSTRINGS)
        return false;

    const char *s = cl.configstrings[cs];
    if (!s || !s[0])
        return false;

    team_a_cs = oth_cs_tdm_team_a_name();
    team_b_cs = oth_cs_tdm_team_b_name();
    if (team_a_cs < 0 || team_a_cs >= MAX_CONFIGSTRINGS ||
        team_b_cs < 0 || team_b_cs >= MAX_CONFIGSTRINGS)
        return false;

    /* Q2PRO-X 1.5: the configstring INDEX arithmetic above stays here — this
     * module is the single owner of OpenTDM's magic indices — but the string
     * grammar and true/pseudo-1v1 team resolution live in the engine-free
     * Ping adaptation core. The HUD and roster adapter therefore classify the
     * same authoritative slot identically, including bare duel player names. */
    return pa_tdm_resolve_team(s, cl.clientinfo[slot].name,
                               cl.configstrings[team_a_cs],
                               cl.configstrings[team_b_cs], out, out_size);
}

/* Q2PRO-X 1.5: exported for the Ping adaptation roster adapter (TZ 11 —
 * "do not copy a second independent set of magic stat/configstring
 * indices").  Deliberately NOT gated on `cl_opentdm_team_hud`: this answers
 * what OpenTDM published, not whether the HUD wants to draw. */
bool OTH_GetTeamLabelForSlot(int slot, char *out, size_t out_size)
{
    return oth_parse_team_label_for_slot(slot, out, out_size);
}

bool OTH_GetPlayerNameForSlot(int slot, char *out, size_t out_size)
{
    if (slot < 0 || slot >= cl.maxclients || slot >= MAX_CLIENTS)
        return false;
    int cs = oth_cs_tdm_spectator_strings() + slot;
    if (cl.csr.general <= 0 || cs >= MAX_CONFIGSTRINGS) return false;
    return OTH_ParseRosterName(cl.configstrings[cs],
        cl.configstrings[cl.csr.playerskins + slot],
        cl.configstrings[oth_cs_tdm_team_a_name()],
        cl.configstrings[oth_cs_tdm_team_b_name()], out, out_size);
}

/* Returns true only when OpenTDM has already exposed both players' current
 * teams through teamplay labels or the authoritative duel team names. Strict:
 * if we cannot confirm team membership from passive authoritative data,
 * we prefer omission over showing an enemy in the HUD. */
static bool oth_same_team(int a, int b)
{
    if (a < 0 || b < 0 || a >= cl.maxclients || b >= cl.maxclients)
        return false;

    char ta_name[64];
    char tb_name[64];

    if (!oth_parse_team_label_for_slot(a, ta_name, sizeof(ta_name)))
        return false;
    if (!oth_parse_team_label_for_slot(b, tb_name, sizeof(tb_name)))
        return false;

    return !Q_stricmp(ta_name, tb_name);
}

/* =========================================================================
 *  OpenTDM detection + local-player-on-team gate
 * ========================================================================= */

static bool oth_configstring_nonempty(int cs)
{
    return cs >= 0 && cs < MAX_CONFIGSTRINGS && cl.configstrings[cs][0];
}

static bool oth_stat_eq(int stat, int value)
{
    return stat >= 0
        && stat < (int)q_countof(cl.frame.ps.stats)
        && cl.frame.ps.stats[stat] == value;
}

static bool oth_stat_is_either(int stat, int a, int b)
{
    return stat >= 0
        && stat < (int)q_countof(cl.frame.ps.stats)
        && (cl.frame.ps.stats[stat] == a || cl.frame.ps.stats[stat] == b);
}

/* Conservative OpenTDM detector.  The original TZ explicitly asked us not
 * to rely on server-name text, and in practice relying only on gamedir is
 * too brittle: public servers can expose OpenTDM protocol state while using
 * a non-literal gamedir string.  Keep the literal gamedir fast path, but
 * accept OpenTDM's own stat->configstring coupling as the authoritative
 * runtime signal. */
static bool oth_is_opentdm(void)
{
    if (cl.gamedir[0] && !Q_stricmp(cl.gamedir, "opentdm"))
        return true;

    if (!oth_connected_in_game())
        return false;

    int team_a_name = oth_cs_tdm_team_a_name();
    int team_b_name = oth_cs_tdm_team_b_name();
    int team_a_status = oth_cs_tdm_team_a_status();
    int team_b_status = oth_cs_tdm_team_b_status();
    int game_status = oth_cs_tdm_game_status();

    if (!oth_stat_eq(OTH_STAT_GAME_STATUS_STRING_INDEX, game_status))
        return false;
    if (!oth_configstring_nonempty(game_status))
        return false;

    if (!oth_stat_is_either(OTH_STAT_FIRST_TEAM_NAME_INDEX,
                            team_a_name, team_b_name))
        return false;
    if (!oth_stat_is_either(OTH_STAT_SECOND_TEAM_NAME_INDEX,
                            team_a_name, team_b_name))
        return false;
    if (!oth_stat_is_either(OTH_STAT_FIRST_TEAM_STATUS_INDEX,
                            team_a_status, team_b_status))
        return false;
    if (!oth_stat_is_either(OTH_STAT_SECOND_TEAM_STATUS_INDEX,
                            team_a_status, team_b_status))
        return false;

    return oth_configstring_nonempty(team_a_name)
        && oth_configstring_nonempty(team_b_name);
}

/* Q2PRO-X 1.5: exported for the Ping adaptation roster adapter. */
bool OTH_IsOpenTDMRuntime(void)
{
    return oth_is_opentdm();
}

/* Spectators can still receive some passive OpenTDM configstrings and
 * scoreboard/team labels, so "has a team label" is not a strong enough
 * activation test by itself. Mirror the same spectator/chase heuristics
 * we already use in other client-side UX modules, and also respect the
 * local spectator userinfo flag: if the local client is marked spectator,
 * in spectator pmove, freeze/chase mode, or has a chase target, the team
 * HUD must stay hidden. Dead players remain eligible — this HUD is meant
 * to stay available to team members even while they are waiting to respawn. */
static bool oth_local_is_spectator_context(void)
{
    if (cls.state != ca_active)
        return false;

    if (info_spectator && info_spectator->integer)
        return true;

    if (cl.frame.ps.pmove.pm_type == PM_SPECTATOR ||
        cl.frame.ps.pmove.pm_type == PM_FREEZE)
        return true;

    if (cl.frame.ps.stats[STAT_CHASE])
        return true;

    return false;
}

/* Q2PRO-X 1.5: exported for the Ping adaptation roster adapter. */
bool OTH_LocalIsSpectatorContext(void)
{
    return oth_local_is_spectator_context();
}

/* True when the local player is on a playable team (TEAM_A / TEAM_B) and
 * OpenTDM has exposed authoritative team data. No skin/group heuristics. */
static bool oth_local_on_team(void)
{
    int me = oth_local_slot();
    if (me < 0 || me >= cl.maxclients)
        return false;

    if (oth_local_is_spectator_context())
        return false;

    char team_name[64];
    return oth_parse_team_label_for_slot(me, team_name, sizeof(team_name));
}

/* =========================================================================
 *  Public activation gate
 * ========================================================================= */

bool OTH_IsActive(void)
{
    if (!oth_master_enabled())        return false;
    if (!oth_connected_in_game())     return false;
    if (!oth_is_opentdm())            return false;
    if (oth_local_is_spectator_context()) return false;
    if (!oth_local_on_team())         return false;
    return true;
}

static const char *oth_inactive_reason(void)
{
    if (!oth_master_enabled())
        return "disabled (cl_opentdm_team_hud is 0)";
    if (!oth_connected_in_game())
        return "not connected to an active game";
    if (!oth_is_opentdm())
        return va("not on OpenTDM / no OpenTDM HUD signals yet (game dir is '%s')",
                  cl.gamedir[0] ? cl.gamedir : "baseq2");
    if (oth_local_is_spectator_context())
        return "spectator/chase mode";
    if (!oth_local_on_team())
        return "local OpenTDM team is not known yet";
    return "unknown activation gate";
}

/* =========================================================================
 *  Passive weapon-model classifier
 *
 *  Generalised version of ghost.c's resolve_class_from_player_ent_ex —
 *  same decoding rules but parameterised by client slot, so we can read
 *  any teammate's currently-held weapon from their player entity.
 *  Works independently of cl_vwep (reads the vwep configstring range
 *  directly, no dependence on whether the rendering pipeline draws it).
 * ========================================================================= */

static oth_weapon_t oth_classify_model_name(const char *name)
{
    if (!name || !name[0]) return OTH_WEAPON_UNKNOWN;
    if (strstr(name, "shotg2")  || strstr(name, "sshotg") || strstr(name, "sshotgun")
        || strstr(name, "w_sshotgun"))                        return OTH_WEAPON_SSHOTGUN;
    if (strstr(name, "shotg")   || strstr(name, "shotgun")
        || strstr(name, "w_shotgun"))                         return OTH_WEAPON_SHOTGUN;
    if (strstr(name, "v_machn") || strstr(name, "w_machinegun"))
                                                              return OTH_WEAPON_MACHINEGUN;
    if (strstr(name, "v_chain") || strstr(name, "w_chaingun"))
                                                              return OTH_WEAPON_CHAINGUN;
    if (strstr(name, "hyperb")  || strstr(name, "v_hblast")
        || strstr(name, "w_hyperblaster"))                    return OTH_WEAPON_HYPERBLASTER;
    if (strstr(name, "v_handgr") || strstr(name, "handgrenade")
        || strstr(name, "a_grenades"))                        return OTH_WEAPON_GRENADES;
    if (strstr(name, "v_launch") || strstr(name, "v_grenl")
        || strstr(name, "w_glauncher"))                       return OTH_WEAPON_GRENADE_LAUNCHER;
    if (strstr(name, "v_rocket") || strstr(name, "w_rl")
        || strstr(name, "w_rlauncher"))                       return OTH_WEAPON_ROCKET_LAUNCHER;
    if (strstr(name, "v_rail")   || strstr(name, "w_railgun"))
                                                              return OTH_WEAPON_RAILGUN;
    if (strstr(name, "v_bfg")    || strstr(name, "w_bfg"))    return OTH_WEAPON_BFG;
    if (strstr(name, "v_blast")  || strstr(name, "w_blaster"))return OTH_WEAPON_BLASTER;
    return OTH_WEAPON_UNKNOWN;
}

/* Historical lookup/resolve copies now route through the shared
 * resolver in vwep.c. Keeps the enum-returning entry point
 * (`oth_resolve_weapon_for_slot`) unchanged so nothing else in
 * this file had to move; the shared resolver covers both the
 * '#'-configstring walk and the modelindex2/skinnum decode. */
static oth_weapon_t oth_resolve_weapon_for_slot(int slot)
{
    char name_buf[MAX_QPATH];
    if (!CL_ResolveVwepNameForSlot(slot, name_buf, sizeof(name_buf)))
        return OTH_WEAPON_UNKNOWN;
    return oth_classify_model_name(name_buf);
}

static const char *oth_weapon_short_name(oth_weapon_t w)
{
    switch (w) {
    case OTH_WEAPON_BLASTER:            return "BL";
    case OTH_WEAPON_SHOTGUN:            return "SG";
    case OTH_WEAPON_SSHOTGUN:           return "SSG";
    case OTH_WEAPON_MACHINEGUN:         return "MG";
    case OTH_WEAPON_CHAINGUN:           return "CG";
    case OTH_WEAPON_GRENADES:           return "HG";
    case OTH_WEAPON_GRENADE_LAUNCHER:   return "GL";
    case OTH_WEAPON_HYPERBLASTER:       return "HB";
    case OTH_WEAPON_ROCKET_LAUNCHER:    return "RL";
    case OTH_WEAPON_RAILGUN:            return "RG";
    case OTH_WEAPON_BFG:                return "BFG";
    default:                            return "--";
    }
}

static bool oth_parse_team_chat_line(const char *line,
                                     char *out_name, size_t out_name_size,
                                     char *out_msg, size_t out_msg_size)
{
    if (!line || line[0] != '(')
        return false;

    const char *close = strstr(line, "): ");
    if (!close)
        return false;

    size_t name_len = (size_t)(close - (line + 1));
    if (name_len == 0 || name_len >= out_name_size)
        return false;

    memcpy(out_name, line + 1, name_len);
    out_name[name_len] = '\0';

    const char *msg = close + 3;
    size_t msg_len = strlen(msg);
    while (msg_len > 0 && (msg[msg_len - 1] == '\n' || msg[msg_len - 1] == '\r'))
        msg_len--;
    if (msg_len == 0)
        return false;
    if (msg_len >= out_msg_size)
        msg_len = out_msg_size - 1;
    memcpy(out_msg, msg, msg_len);
    out_msg[msg_len] = '\0';
    return true;
}

/* =========================================================================
 *  ID-view passive capture + target resolution
 *
 *  When STAT_ID_VIEW_INDEX carries a valid configstring index, parse the
 *  configstring for "name hp/armor/power". Resolve the teammate the
 *  local player is currently looking at by picking the same-team client
 *  closest to the local view forward ray. Only bind the update if the
 *  resolved target is unambiguous AND its name prefix matches the parsed
 *  string. Name-only fallback is explicitly forbidden by the TZ.
 * ========================================================================= */

static bool oth_parse_id_view_line(const char *line,
                                   char *out_name, size_t out_name_size,
                                   int *out_hp, int *out_armor, int *out_pa)
{
    if (!line || !line[0]) return false;

    /* Take the first whitespace-delimited token as the name. OpenTDM may
     * use non-breaking whitespace-equivalents in the name; we don't try
     * to be clever — if the first token looks like a bare integer the
     * line is almost certainly not an ID-view update. */
    const char *p = line;
    while (*p && (*p == ' ' || *p == '\t')) p++;
    const char *name_start = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    size_t name_len = (size_t)(p - name_start);
    if (name_len == 0 || name_len >= out_name_size) return false;
    memcpy(out_name, name_start, name_len);
    out_name[name_len] = '\0';

    /* Extract up to three decimal integers from the rest of the line.
     * Separators are flexible: '/', '+', '|', ' ', '%', ','. Keeps the
     * parser robust across OpenTDM formatting variations. */
    int nums[3] = { -1, -1, -1 };
    int n = 0;
    while (*p && n < 3) {
        while (*p && !((*p >= '0' && *p <= '9') || *p == '-')) p++;
        if (!*p) break;
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        nums[n++] = (int)v;
        p = end;
    }
    if (n == 0) return false;
    *out_hp    = nums[0];
    *out_armor = (n > 1) ? nums[1] : -1;
    *out_pa    = (n > 2) ? nums[2] : -1;
    return true;
}

/* Resolve the same-team teammate the local player is currently looking at.
 * Uses angular distance from the local view-forward axis as the score;
 * skips enemy and self. Returns -1 if no confident match. */
static int oth_resolve_id_target(void)
{
    int me = oth_local_slot();
    if (me < 0) return -1;

    vec3_t forward;
    AngleVectors(cl.refdef.viewangles, forward, NULL, NULL);
    vec3_t origin;
    VectorCopy(cl.refdef.vieworg, origin);

    float best_cos = 0.985f;        /* ~10° cone, conservative */
    int   best_slot = -1;
    int   ambiguous_at = 0;

    for (int i = 0; i < cl.maxclients; i++) {
        if (i == me) continue;
        if (!cl.clientinfo[i].name[0]) continue;
        if (!oth_same_team(me, i)) continue;

        int entnum = i + 1;
        if (entnum < 1 || entnum >= MAX_EDICTS) continue;
        const centity_t *ent = &cl_entities[entnum];
        /* require that we actually have fresh entity state for the slot */
        if (ent->serverframe != cl.frame.number) continue;

        vec3_t to;
        VectorSubtract(ent->current.origin, origin, to);
        float dist = VectorNormalize(to);
        if (dist < 8.0f) continue; /* right on top of them — angle unreliable */
        float c = DotProduct(to, forward);
        if (c > best_cos) {
            if (best_slot >= 0) ambiguous_at++;
            best_cos = c;
            best_slot = i;
        }
    }

    /* If two candidates tied inside the cone, refuse to guess. Skipping
     * is explicitly acceptable per the TZ; a wrong bind is not. */
    if (ambiguous_at > 0 && best_cos < 0.995f)
        return -1;

    return best_slot;
}

/* =========================================================================
 *  Frame update — passive capture driver
 * ========================================================================= */

static void oth_update_weapons(void)
{
    int me = oth_local_slot();
    for (int i = 0; i < cl.maxclients; i++) {
        if (i == me) continue;
        if (!cl.clientinfo[i].name[0]) continue;
        if (!oth_same_team(me, i)) {
            oth_cache[i].valid = false;
            continue;
        }
        int entnum = i + 1;
        if (entnum < 1 || entnum >= MAX_EDICTS) continue;
        const centity_t *ent = &cl_entities[entnum];
        if (ent->serverframe != cl.frame.number) continue;

        oth_weapon_t w = oth_resolve_weapon_for_slot(i);
        oth_cache_t *c = &oth_cache[i];
        oth_prepare_cache_slot(c, i, cl.clientinfo[i].name);
        if (w != OTH_WEAPON_UNKNOWN && w != c->weapon) {
            c->weapon         = w;
            c->have_weapon    = true;
            c->last_weapon_ms = cls.realtime;
        } else if (w != OTH_WEAPON_UNKNOWN && !c->have_weapon) {
            c->weapon         = w;
            c->have_weapon    = true;
            c->last_weapon_ms = cls.realtime;
        }
        c->valid = true;
    }
}

static void oth_update_id_view(void)
{
    /* OpenTDM sets stats[STAT_ID_VIEW_INDEX] to a CS index when the
     * local player is looking at a teammate. Reading directly — passive,
     * no command issued. */
    int stat_val = 0;
    if (STAT_ID_VIEW_INDEX < (int)q_countof(cl.frame.ps.stats))
        stat_val = cl.frame.ps.stats[STAT_ID_VIEW_INDEX];
    if (stat_val <= 0) return;
    if (stat_val != oth_cs_tdm_id_view()) return;
    if (stat_val >= MAX_CONFIGSTRINGS) return;

    const char *line = cl.configstrings[stat_val];
    if (!line || !line[0]) return;

    char  parsed_name[MAX_CLIENT_NAME];
    int   hp, armor, pa;
    if (!oth_parse_id_view_line(line, parsed_name, sizeof(parsed_name), &hp, &armor, &pa))
        return;

    /* Resolve the teammate the player is looking at — angular match —
     * and require the resolved slot's client name to prefix-match the
     * parsed name. This is the binding safeguard required by the TZ:
     * same-frame angular resolution AND name agreement. Neither alone
     * is enough to bind. */
    int slot = oth_resolve_id_target();
    if (slot < 0) return;

    const char *resolved_name = cl.clientinfo[slot].name;
    size_t pn = strlen(parsed_name);
    /* Allow trailing colour-code suffixes in resolved name. */
    if (pn == 0 || Q_strncasecmp(resolved_name, parsed_name, pn) != 0)
        return;

    oth_cache_t *c  = &oth_cache[slot];
    oth_prepare_cache_slot(c, slot, resolved_name);
    if (hp    >= 0)      c->hp       = hp;
    if (armor >= 0)      c->armor    = armor;
    if (pa >= 0) {
        c->pa_cells = pa;
        c->have_pa = true;
    } else {
        c->pa_cells = 0;
        c->have_pa = false;
    }
    c->have_hap     = true;
    c->last_hap_ms  = cls.realtime;
    c->valid        = true;
}

void OTH_FrameUpdate(void)
{
    if (!OTH_IsActive()) return;
    oth_update_weapons();
    oth_update_id_view();
}

void OTH_ObserveChatLine(const char *line)
{
    if (!OTH_IsActive())
        return;
    if (!cl_opentdm_team_hud_show_teamchat || !cl_opentdm_team_hud_show_teamchat->integer)
        return;

    char parsed_name[MAX_CLIENT_NAME];
    char parsed_msg[sizeof(oth_cache[0].last_team_msg)];
    if (!oth_parse_team_chat_line(line, parsed_name, sizeof(parsed_name),
                                  parsed_msg, sizeof(parsed_msg)))
        return;

    int me = oth_local_slot();
    if (me < 0 || me >= cl.maxclients)
        return;

    for (int i = 0; i < cl.maxclients; i++) {
        if (!cl.clientinfo[i].name[0])
            continue;
        if (Q_stricmp(cl.clientinfo[i].name, parsed_name))
            continue;
        if (!oth_same_team(me, i))
            return;

        oth_cache_t *c = &oth_cache[i];
        oth_prepare_cache_slot(c, i, cl.clientinfo[i].name);
        Q_strlcpy(c->last_team_msg, parsed_msg, sizeof(c->last_team_msg));
        c->have_team_msg = true;
        c->last_team_msg_ms = cls.realtime;
        c->valid = true;
        return;
    }
}

/* =========================================================================
 *  HUD position / edit mode (LAGHAX-style public API)
 * ========================================================================= */

bool OTH_GetHudPosition(int *x, int *y)
{
    if (!cl_opentdm_team_hud_x || !cl_opentdm_team_hud_y) return false;
    int vx = cl_opentdm_team_hud_x->integer;
    int vy = cl_opentdm_team_hud_y->integer;
    if (vx == OTH_POS_UNSET || vy == OTH_POS_UNSET) return false;
    if (x) *x = vx;
    if (y) *y = vy;
    return true;
}

void OTH_SetHudPosition(int x, int y)
{
    Cvar_SetInteger(cl_opentdm_team_hud_x, x, FROM_CODE);
    Cvar_SetInteger(cl_opentdm_team_hud_y, y, FROM_CODE);
}

void OTH_ResetHudPosition(void)
{
    Cvar_SetInteger(cl_opentdm_team_hud_x, OTH_POS_UNSET, FROM_CODE);
    Cvar_SetInteger(cl_opentdm_team_hud_y, OTH_POS_UNSET, FROM_CODE);
}

bool OTH_IsHudWorkspaceFull(void)
{
    return cl_opentdm_team_hud_pillarbox_workspace
        && cl_opentdm_team_hud_pillarbox_workspace->integer > 0
        && scr_present.width  > 0
        && scr_present.height > 0
        && (scr_present.x > 0 || scr_present.y > 0
         || scr_present.width  < r_config.width
         || scr_present.height < r_config.height);
}

bool OTH_HudEditActive(void)
{
    return oth_edit_active && OTH_IsActive();
}

void OTH_HudEditToggle(void)
{
    if (!OTH_IsActive()) return;
    oth_edit_active = !oth_edit_active;
    oth_dragging    = false;
}

bool OTH_HudContainsWindowPoint(int mx, int my)
{
    if (oth_draw_rect_w <= 0 || oth_draw_rect_h <= 0) return false;
    return mx >= oth_draw_rect_x && mx < oth_draw_rect_x + oth_draw_rect_w
        && my >= oth_draw_rect_y && my < oth_draw_rect_y + oth_draw_rect_h;
}

void OTH_SetHudDrawRect(int win_x, int win_y, int win_w, int win_h)
{
    oth_draw_rect_x = win_x;
    oth_draw_rect_y = win_y;
    oth_draw_rect_w = win_w;
    oth_draw_rect_h = win_h;
}

void OTH_SetHudSettingsButtonRect(int win_x, int win_y, int win_w, int win_h)
{
    oth_cfg_rect_valid = true;
    oth_cfg_rect_x = win_x;
    oth_cfg_rect_y = win_y;
    oth_cfg_rect_w = win_w;
    oth_cfg_rect_h = win_h;
}

/* Convert raw window-pixel coords to HUD-logical coords using the same
 * arithmetic as LAGHAX HUD. */
static void oth_win_to_hud(int wx, int wy, int *hx, int *hy)
{
    float scale = SCR_GetHudScale() > 0 ? SCR_GetHudScale() : 1.0f;
    scale *= OTH_GetScale();
    int origin_x = OTH_IsHudWorkspaceFull() ? 0 : scr_present.x;
    int origin_y = OTH_IsHudWorkspaceFull() ? 0 : scr_present.y;
    *hx = (int)((wx - origin_x) * scale + 0.5f);
    *hy = (int)((wy - origin_y) * scale + 0.5f);
}

bool OTH_HudKeyEvent(int key, bool down)
{
    if (!OTH_HudEditActive()) return false;
    if (!down) {
        if (key == K_MOUSE1) { oth_dragging = false; return true; }
        return false;
    }
    switch (key) {
    case K_ESCAPE:
    case K_ENTER:
    case K_KP_ENTER:
        oth_edit_active = false;
        oth_dragging    = false;
        return true;
    case K_MOUSE1: {
        if (oth_cfg_rect_valid &&
            oth_point_in_rect(oth_mouse_win_x, oth_mouse_win_y,
                              oth_cfg_rect_x, oth_cfg_rect_y,
                              oth_cfg_rect_w, oth_cfg_rect_h)) {
            oth_edit_active = false;
            oth_dragging = false;
            UI_OpenMenu(UIMENU_DEFAULT);
            Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_opentdm_teamhud\n");
            return true;
        }

        /* Start drag only if click landed on the widget. */
        if (!OTH_HudContainsWindowPoint(oth_mouse_win_x, oth_mouse_win_y))
            return false;
        oth_dragging = true;
        oth_drag_mx  = oth_mouse_win_x;
        oth_drag_my  = oth_mouse_win_y;
        int ox, oy;
        if (!OTH_GetHudPosition(&ox, &oy)) {
            /* Default anchor: top-right. Compute from current draw rect. */
            int hud_w = scr_present.width  > 0 ? scr_present.width  : r_config.width;
            (void)hud_w;
            int hx, hy;
            oth_win_to_hud(oth_draw_rect_x, oth_draw_rect_y, &hx, &hy);
            ox = hx; oy = hy;
        }
        oth_drag_ox = ox;
        oth_drag_oy = oy;
        return true;
    }
    }
    return false;
}

void OTH_HudMouseEvent(int mx, int my)
{
    oth_mouse_win_x = mx;
    oth_mouse_win_y = my;
    if (!OTH_HudEditActive() || !oth_dragging) return;
    int dx_w = mx - oth_drag_mx;
    int dy_w = my - oth_drag_my;
    float scale = SCR_GetHudScale() > 0 ? SCR_GetHudScale() : 1.0f;
    scale *= OTH_GetScale();
    int dx_h = (int)(dx_w * scale + 0.5f);
    int dy_h = (int)(dy_w * scale + 0.5f);
    OTH_SetHudPosition(oth_drag_ox + dx_h, oth_drag_oy + dy_h);
}

bool OTH_HudHandleClick(void)
{
    if (!OTH_IsActive())
        return false;
    if (!oth_cfg_rect_valid)
        return false;
    if (!oth_point_in_rect(oth_mouse_win_x, oth_mouse_win_y,
                           oth_cfg_rect_x, oth_cfg_rect_y,
                           oth_cfg_rect_w, oth_cfg_rect_h))
        return false;

    UI_OpenMenu(UIMENU_DEFAULT);
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_opentdm_teamhud\n");
    return true;
}

/* =========================================================================
 *  Command handlers
 * ========================================================================= */

static void OTH_HudEditCmd_f(void)
{
    if (!OTH_IsActive()) {
        Com_Printf("OpenTDM Team HUD is not active right now: %s.\n",
                   oth_inactive_reason());
        return;
    }
    OTH_HudEditToggle();
    IN_Activate();
}

static void OTH_HudToggleCmd_f(void)
{
    if (!cl_opentdm_team_hud)
        return;

    int enabled = cl_opentdm_team_hud->integer ? 0 : 1;
    Cvar_SetInteger(cl_opentdm_team_hud, enabled, FROM_CONSOLE);

    if (!enabled) {
        Com_Printf("OpenTDM Team HUD disabled.\n");
        return;
    }

    if (OTH_IsActive()) {
        Com_Printf("OpenTDM Team HUD enabled.\n");
    } else {
        Com_Printf("OpenTDM Team HUD enabled, but not visible yet: %s.\n",
                   oth_inactive_reason());
    }
}

static void OTH_HudResetCmd_f(void)
{
    OTH_ResetHudPosition();
    Com_Printf("OpenTDM Team HUD position reset to default.\n");
}

static const cmdreg_t oth_cmds[] = {
    { "opentdm_team_hud_toggle", OTH_HudToggleCmd_f },
    { "opentdm_team_hud_edit",   OTH_HudEditCmd_f   },
    { "opentdm_team_hud_reset",  OTH_HudResetCmd_f  },
    { NULL }
};

/* =========================================================================
 *  HUD rendering
 * ========================================================================= */

#define OTH_NAME_CHARS      8
#define OTH_NUM_CHARS       3
#define OTH_WPN_CHARS       3
#define OTH_AGE_CHARS       5
#define OTH_CHAT_CHARS_MIN  12
#define OTH_CHAT_CHARS_MAX  48
#define OTH_PAD             4
#define OTH_ROWS_MAX        MAX_CLIENTS

/* Freshness tier for H/A/P presentation. */
typedef enum { OTH_FRESH, OTH_WARM, OTH_CRITICAL, OTH_EXPIRED } oth_freshness_t;

static unsigned oth_stale_thresh_ms(void)
{
    unsigned sec = cl_opentdm_team_hud_stale_sec
                 ? (unsigned)cl_opentdm_team_hud_stale_sec->integer
                 : 20u;
    if (sec < 1u)
        sec = 1u;
    if (sec > 3600u)
        sec = 3600u;
    return sec * 1000u;
}

static unsigned oth_fresh_thresh_ms(unsigned stale_thresh_ms)
{
    unsigned sec = cl_opentdm_team_hud_fresh_sec
                 ? (unsigned)cl_opentdm_team_hud_fresh_sec->integer
                 : 10u;
    unsigned fresh_thresh_ms;

    if (sec < 1u)
        sec = 1u;
    if (sec > 3600u)
        sec = 3600u;

    fresh_thresh_ms = sec * 1000u;
    if (fresh_thresh_ms > stale_thresh_ms)
        fresh_thresh_ms = stale_thresh_ms;

    return fresh_thresh_ms;
}

static oth_freshness_t oth_freshness_tier(unsigned last_ms, unsigned now_ms)
{
    if (last_ms == 0) return OTH_EXPIRED;
    unsigned dt = now_ms - last_ms;
    unsigned stale_thresh = oth_stale_thresh_ms();
    unsigned fresh_thresh = oth_fresh_thresh_ms(stale_thresh);

    if (dt < fresh_thresh)
        return OTH_FRESH;

    if (dt >= stale_thresh)
        return OTH_EXPIRED;

    unsigned warm_cut = fresh_thresh + (stale_thresh - fresh_thresh) / 2u;

    if (dt < warm_cut)
        return OTH_WARM;

    return OTH_CRITICAL;
}

static uint32_t oth_freshness_color(oth_freshness_t t, uint8_t a)
{
    switch (t) {
    case OTH_FRESH:    return MakeColor(90, 255, 120, a);
    case OTH_WARM:     return MakeColor(255, 220, 80, a);
    case OTH_CRITICAL: return MakeColor(255, 90, 90, a);
    default:           return MakeColor(110, 110, 110, a);
    }
}

static const char *oth_freshness_label(oth_freshness_t t, unsigned last_ms, unsigned now_ms,
                                       char *buf, size_t buf_size)
{
    if (last_ms == 0 || t == OTH_EXPIRED) return "";
    if (t == OTH_FRESH) return "fresh";
    unsigned dt = (now_ms - last_ms);
    Q_snprintf(buf, buf_size, "%u.%us", dt / 1000, (dt / 100) % 10);
    return buf;
}

static void oth_format_num_field(bool have, int value, char *buf, size_t buf_size)
{
    if (have) {
        Q_snprintf(buf, buf_size, "%3d", value);
    } else {
        Q_snprintf(buf, buf_size, "   ");
    }
}

void OTH_Draw(int hud_w, int hud_h, qhandle_t font_pic)
{
    if (!OTH_IsActive()) return;

    const int CW    = CONCHAR_WIDTH;
    const int CH    = CONCHAR_HEIGHT;
    const int PAD   = OTH_PAD;

    /* Collect teammate slots in stable client-slot order (local player
     * excluded). */
    int me = oth_local_slot();
    int rows[OTH_ROWS_MAX];
    int n_rows = 0;
    for (int i = 0; i < cl.maxclients && n_rows < OTH_ROWS_MAX; i++) {
        if (i == me) continue;
        if (!cl.clientinfo[i].name[0]) continue;
        if (!oth_same_team(me, i)) continue;
        rows[n_rows++] = i;
    }

    /* Widget dimensions and dynamic columns. */
    int show_weapon    = cl_opentdm_team_hud_show_weapon     ? cl_opentdm_team_hud_show_weapon->integer     : 1;
    int show_powera    = cl_opentdm_team_hud_show_powerarmor ? cl_opentdm_team_hud_show_powerarmor->integer : 1;
    int show_freshness = cl_opentdm_team_hud_show_freshness  ? cl_opentdm_team_hud_show_freshness->integer  : 1;
    int show_teamchat  = cl_opentdm_team_hud_show_teamchat   ? cl_opentdm_team_hud_show_teamchat->integer   : 1;
    int chat_chars     = cl_opentdm_team_hud_width ? cl_opentdm_team_hud_width->integer : 18;
    if (chat_chars < OTH_CHAT_CHARS_MIN) chat_chars = OTH_CHAT_CHARS_MIN;
    if (chat_chars > OTH_CHAT_CHARS_MAX) chat_chars = OTH_CHAT_CHARS_MAX;

    bool any_hp = false, any_ar = false, any_pa = false;
    bool any_weapon = false, any_age = false;
    unsigned now = cls.realtime;

    for (int r = 0; r < n_rows; r++) {
        const oth_cache_t *c = &oth_cache[rows[r]];
        oth_freshness_t hapt = oth_freshness_tier(c->have_hap ? c->last_hap_ms : 0, now);
        oth_freshness_t wpt = oth_freshness_tier(c->have_weapon ? c->last_weapon_ms : 0, now);

        if (c->have_hap && hapt != OTH_EXPIRED) {
            any_hp = true;
            any_ar = true;
            if (show_freshness)
                any_age = true;
            if (show_powera && c->have_pa)
                any_pa = true;
        }
        if (show_weapon && c->have_weapon && wpt != OTH_EXPIRED) {
            any_weapon = true;
            if (show_freshness)
                any_age = true;
        }
    }

    int x_name = 0;
    int x_hp = -1, x_ar = -1, x_pa = -1, x_wpn = -1, x_age = -1, x_msg = -1;
    int row_chars = OTH_NAME_CHARS;

    if (any_hp)  { x_hp  = row_chars + 1; row_chars = x_hp  + OTH_NUM_CHARS; }
    if (any_ar)  { x_ar  = row_chars + 1; row_chars = x_ar  + OTH_NUM_CHARS; }
    if (any_pa)  { x_pa  = row_chars + 1; row_chars = x_pa  + OTH_NUM_CHARS; }
    if (any_weapon) { x_wpn = row_chars + 1; row_chars = x_wpn + OTH_WPN_CHARS; }
    if (show_freshness && any_age) { x_age = row_chars + 1; row_chars = x_age + OTH_AGE_CHARS; }
    if (show_teamchat) { x_msg = row_chars + 1; row_chars = x_msg + chat_chars; }

    int header_rows = n_rows > 0 ? 1 : 0;
    int body_rows = n_rows > 0 ? n_rows : 1;  /* "(no teammates)" placeholder */
    int OW = row_chars * CW;
    int OH = CH /*title*/ + 2 + header_rows * (CH + 1) + body_rows * (CH + 1);
    int FULL_W = OW + PAD * 2;
    int FULL_H = OH + PAD * 2;

    float own_alpha = cl_opentdm_team_hud_alpha
                    ? Cvar_ClampValue(cl_opentdm_team_hud_alpha, 0, 1)
                    : 0.85f;
    float protected_alpha = own_alpha * SCR_OledGetUiAlpha();

    /* Position: saved cvar or default (top-left of content, below laghax). */
    int ox, oy;
    int custom_x, custom_y;
    if (OTH_GetHudPosition(&custom_x, &custom_y)) {
        ox = custom_x + PAD;
        oy = custom_y + PAD;
    } else {
        ox = PAD + 4;
        oy = PAD + 4 + (CH * 5);  /* leave room at the very top for stock HUD bits */
    }

    /* Clamp to workspace so a stale saved position can't exile the HUD. */
    if (ox - PAD < 0) ox = PAD;
    if (oy - PAD < 0) oy = PAD;
    if (ox - PAD + FULL_W > hud_w) ox = hud_w - FULL_W + PAD;
    if (oy - PAD + FULL_H > hud_h) oy = hud_h - FULL_H + PAD;

    /* Background + frame. */
    R_DrawFill32(ox - PAD, oy - PAD, FULL_W, FULL_H,
                 oth_scale_color_alpha(MakeColor(0, 0, 0, 180), protected_alpha));
    if (OTH_HudEditActive()) {
        uint32_t edge = oth_scale_color_alpha(MakeColor(120, 200, 255, 220), protected_alpha);
        int bx = ox - PAD, by = oy - PAD, bw = FULL_W, bh = FULL_H;
        R_DrawFill32(bx,          by,          bw, 1,  edge);
        R_DrawFill32(bx,          by + bh - 1, bw, 1,  edge);
        R_DrawFill32(bx,          by,          1,  bh, edge);
        R_DrawFill32(bx + bw - 1, by,          1,  bh, edge);
    }

    oth_cfg_rect_valid = false;

    /* Small settings gear in the top-right corner of the widget. Mirrors
     * the laghax HUD model so users have a consistent discoverable path to
     * the dedicated settings page without entering edit mode first. */
    {
        int cfg_w = CH + 4;
        int cfg_h = CH + 2;
        int cfg_x = ox - PAD + FULL_W - cfg_w - 3;
        int cfg_y = oy - PAD + 3;
        oth_draw_gear_button(cfg_x, cfg_y, cfg_w, cfg_h,
                             oth_scale_color_alpha(MakeColor(40, 45, 65, 210), protected_alpha),
                             oth_scale_color_alpha(MakeColor(200, 220, 255, 255), protected_alpha));
        int origin_x = OTH_IsHudWorkspaceFull() ? 0 : scr_present.x;
        int origin_y = OTH_IsHudWorkspaceFull() ? 0 : scr_present.y;
        float draw_scale = SCR_GetHudScale() > 0 ? SCR_GetHudScale() : 1.0f;
        draw_scale *= OTH_GetScale();
        float inv_scale = draw_scale > 0 ? 1.0f / draw_scale : 1.0f;
        OTH_SetHudSettingsButtonRect(
            (int)(cfg_x * inv_scale + 0.5f) + origin_x,
            (int)(cfg_y * inv_scale + 0.5f) + origin_y,
            (int)(cfg_w * inv_scale + 0.5f),
            (int)(cfg_h * inv_scale + 0.5f));
    }

    /* Title row. */
    char title[64];
    Q_snprintf(title, sizeof(title), "TEAM (%d)", n_rows);
    R_SetColor(oth_scale_color_alpha(MakeColor(150, 200, 255, 255), protected_alpha));
    oth_draw_chrome(ox, oy, 0, MAX_STRING_CHARS, title, font_pic);
    R_ClearColor();
    int y = oy + CH + 2;

    if (n_rows > 0) {
        R_SetColor(oth_scale_color_alpha(MakeColor(135, 155, 185, 255), protected_alpha));
        oth_draw_chrome(ox + CW * x_name, y, 0, OTH_NAME_CHARS, "NAME", font_pic);
        if (x_hp >= 0)  oth_draw_chrome(ox + CW * x_hp,  y, 0, OTH_NUM_CHARS, "HP", font_pic);
        if (x_ar >= 0)  oth_draw_chrome(ox + CW * x_ar,  y, 0, OTH_NUM_CHARS, "AR", font_pic);
        if (x_pa >= 0)  oth_draw_chrome(ox + CW * x_pa,  y, 0, OTH_NUM_CHARS, "PA", font_pic);
        if (x_wpn >= 0) oth_draw_chrome(ox + CW * x_wpn, y, 0, OTH_WPN_CHARS, "WPN", font_pic);
        if (x_age >= 0) oth_draw_chrome(ox + CW * x_age, y, 0, OTH_AGE_CHARS, "AGE", font_pic);
        if (x_msg >= 0) oth_draw_chrome(ox + CW * x_msg, y, 0, chat_chars, "LAST MSG", font_pic);
        R_ClearColor();
        y += CH + 1;
    }

    if (n_rows == 0) {
        R_SetColor(oth_scale_color_alpha(MakeColor(140, 140, 160, 255), protected_alpha));
        oth_draw_chrome(ox, y, 0, MAX_STRING_CHARS, "(no teammates)", font_pic);
        R_ClearColor();
    }

    for (int r = 0; r < n_rows; r++) {
        int slot = rows[r];
        const oth_cache_t *c = &oth_cache[slot];
        const char *nm = cl.clientinfo[slot].name;

        /* Column 1 — name, 8 cells, left-aligned, truncated. */
        char name_col[10];
        Q_strlcpy(name_col, nm, sizeof(name_col));
        R_SetColor(oth_scale_color_alpha(MakeColor(220, 220, 240, 255), protected_alpha));
        R_DrawString(ox + CW * x_name, y, 0, OTH_NAME_CHARS, name_col, font_pic);
        R_ClearColor();

        oth_freshness_t hapt = oth_freshness_tier(c->have_hap ? c->last_hap_ms : 0, now);
        bool have_hap_now = c->have_hap && hapt != OTH_EXPIRED;
        bool have_pa_now = have_hap_now && c->have_pa;

        if (x_hp >= 0) {
            char hp_buf[8];
            oth_format_num_field(have_hap_now, c->hp, hp_buf, sizeof(hp_buf));
            if (hp_buf[0]) {
                R_SetColor(oth_scale_color_alpha(oth_freshness_color(hapt, 255), protected_alpha));
                oth_draw_chrome(ox + CW * x_hp, y, 0, OTH_NUM_CHARS, hp_buf, font_pic);
                R_ClearColor();
            }
        }
        if (x_ar >= 0) {
            char ar_buf[8];
            oth_format_num_field(have_hap_now, c->armor, ar_buf, sizeof(ar_buf));
            if (ar_buf[0]) {
                R_SetColor(oth_scale_color_alpha(oth_freshness_color(hapt, 255), protected_alpha));
                oth_draw_chrome(ox + CW * x_ar, y, 0, OTH_NUM_CHARS, ar_buf, font_pic);
                R_ClearColor();
            }
        }
        if (x_pa >= 0) {
            char pa_buf[8];
            oth_format_num_field(have_pa_now, c->pa_cells, pa_buf, sizeof(pa_buf));
            if (pa_buf[0]) {
                R_SetColor(oth_scale_color_alpha(oth_freshness_color(hapt, 255), protected_alpha));
                oth_draw_chrome(ox + CW * x_pa, y, 0, OTH_NUM_CHARS, pa_buf, font_pic);
                R_ClearColor();
            }
        }

        /* Weapon column. */
        oth_freshness_t wpt = oth_freshness_tier(c->have_weapon ? c->last_weapon_ms : 0, now);
        bool have_weapon_now = c->have_weapon && wpt != OTH_EXPIRED;
        if (x_wpn >= 0) {
            const char *wp = have_weapon_now ? oth_weapon_short_name(c->weapon) : "";
            if (wp[0]) {
                R_SetColor(oth_scale_color_alpha(oth_freshness_color(wpt, 255), protected_alpha));
                R_DrawString(ox + CW * x_wpn, y, 0, OTH_WPN_CHARS, wp, font_pic);
                R_ClearColor();
            }
        }

        if (x_age >= 0) {
            char freshbuf[16];
            const char *fresh = "";
            oth_freshness_t aged = OTH_EXPIRED;
            unsigned aged_ms = 0;
            if (have_hap_now) {
                fresh = oth_freshness_label(hapt, c->last_hap_ms, now, freshbuf, sizeof(freshbuf));
                aged = hapt;
                aged_ms = c->last_hap_ms;
            }
            if (have_weapon_now && (!aged_ms || c->last_weapon_ms > aged_ms)) {
                fresh = oth_freshness_label(wpt, c->last_weapon_ms, now, freshbuf, sizeof(freshbuf));
                aged = wpt;
                aged_ms = c->last_weapon_ms;
            }
            if (fresh[0]) {
                R_SetColor(oth_scale_color_alpha(oth_freshness_color(aged, 255), protected_alpha));
                oth_draw_chrome(ox + CW * x_age, y, 0, OTH_AGE_CHARS, fresh, font_pic);
                R_ClearColor();
            }
        }

        if (x_msg >= 0) {
            const char *msg = c->have_team_msg ? c->last_team_msg : "";
            R_SetColor(oth_scale_color_alpha(MakeColor(90, 235, 255, 255), protected_alpha));
            R_DrawString(ox + CW * x_msg, y, 0, chat_chars, msg, font_pic);
            R_ClearColor();
        }

        y += CH + 1;
    }

    /* Cache the drawn rect in raw window pixels for mouse hit-testing. */
    {
        float draw_scale = SCR_GetHudScale() > 0 ? SCR_GetHudScale() : 1.0f;
        draw_scale *= OTH_GetScale();
        float inv_scale = draw_scale > 0 ? 1.0f / draw_scale : 1.0f;
        int origin_x = OTH_IsHudWorkspaceFull() ? 0 : scr_present.x;
        int origin_y = OTH_IsHudWorkspaceFull() ? 0 : scr_present.y;
        int bx_h = ox - PAD, by_h = oy - PAD;
        int rect_x = (int)(bx_h * inv_scale + 0.5f) + origin_x;
        int rect_y = (int)(by_h * inv_scale + 0.5f) + origin_y;
        int rect_w = (int)(FULL_W * inv_scale + 0.5f);
        int rect_h = (int)(FULL_H * inv_scale + 0.5f);
        OTH_SetHudDrawRect(rect_x, rect_y, rect_w, rect_h);
        if (protected_alpha>0) AH_PickWindow(AH_TEAM,(vrect_t){rect_x,rect_y,rect_w,rect_h});
    }
}

/* =========================================================================
 *  Init
 * ========================================================================= */

void OTH_Init(void)
{
    cl_opentdm_team_hud =
        Cvar_Get("cl_opentdm_team_hud", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_alpha =
        Cvar_Get("cl_opentdm_team_hud_alpha", "0.85",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_scale =
        Cvar_Get("cl_opentdm_team_hud_scale", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_width =
        Cvar_Get("cl_opentdm_team_hud_width", "18",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_pillarbox_workspace =
        Cvar_Get("cl_opentdm_team_hud_pillarbox_workspace", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_x =
        Cvar_Get("cl_opentdm_team_hud_x", "-1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_y =
        Cvar_Get("cl_opentdm_team_hud_y", "-1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_show_weapon =
        Cvar_Get("cl_opentdm_team_hud_show_weapon", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_show_powerarmor =
        Cvar_Get("cl_opentdm_team_hud_show_powerarmor", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_show_freshness =
        Cvar_Get("cl_opentdm_team_hud_show_freshness", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_fresh_sec =
        Cvar_Get("cl_opentdm_team_hud_fresh_sec", "10",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_stale_sec =
        Cvar_Get("cl_opentdm_team_hud_stale_sec", "20",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_opentdm_team_hud_show_teamchat =
        Cvar_Get("cl_opentdm_team_hud_show_teamchat", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_Register(oth_cmds);

    memset(oth_cache, 0, sizeof(oth_cache));
}
