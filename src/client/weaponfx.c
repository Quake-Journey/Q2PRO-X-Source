/*
 * Q2PRO-X Weapon Parts Visibility — implementation.
 *
 * See weaponfx.h for architectural overview. This module only registers
 * cvars, answers visibility questions, and prints diagnostics; it never
 * mutates any cvar, never touches the weapon-predict admission gate, and
 * never dispatches sound.
 */

#include "client.h"
#include "weaponfx.h"

static cvar_t *cl_weaponfx_vis_enable;
static cvar_t *cl_weaponfx_vis_own_predicted;
static cvar_t *cl_weaponfx_vis_own_server;
static cvar_t *cl_weaponfx_vis_other;

static cvar_t *cl_weaponfx_vis_muzzle;
static cvar_t *cl_weaponfx_vis_muzzle_light;
static cvar_t *cl_weaponfx_vis_hitscan;
static cvar_t *cl_weaponfx_vis_projectiles;
static cvar_t *cl_weaponfx_vis_trails;
static cvar_t *cl_weaponfx_vis_impact_wall;
static cvar_t *cl_weaponfx_vis_impact_flesh;
static cvar_t *cl_weaponfx_vis_explosion_visual;
static cvar_t *cl_weaponfx_vis_explosion_particles;
static cvar_t *cl_weaponfx_vis_explosion_light;
static cvar_t *cl_weaponfx_vis_hit_markers;

static bool wfx_source_allowed(wfx_source_t src)
{
    switch (src) {
    case WFX_SRC_OWN_PREDICTED:
        return cl_weaponfx_vis_own_predicted && cl_weaponfx_vis_own_predicted->integer;
    case WFX_SRC_OWN_SERVER:
        return cl_weaponfx_vis_own_server && cl_weaponfx_vis_own_server->integer;
    case WFX_SRC_OTHER:
        return cl_weaponfx_vis_other && cl_weaponfx_vis_other->integer;
    }
    return true;
}

static bool wfx_component_allowed(wfx_component_t comp)
{
    switch (comp) {
    case WFX_C_MUZZLE:
        return cl_weaponfx_vis_muzzle && cl_weaponfx_vis_muzzle->integer;
    case WFX_C_MUZZLE_LIGHT:
        return cl_weaponfx_vis_muzzle_light && cl_weaponfx_vis_muzzle_light->integer;
    case WFX_C_HITSCAN:
        return cl_weaponfx_vis_hitscan && cl_weaponfx_vis_hitscan->integer;
    case WFX_C_PROJECTILE:
        return cl_weaponfx_vis_projectiles && cl_weaponfx_vis_projectiles->integer;
    case WFX_C_TRAIL:
        return cl_weaponfx_vis_trails && cl_weaponfx_vis_trails->integer;
    case WFX_C_IMPACT_WALL:
        return cl_weaponfx_vis_impact_wall && cl_weaponfx_vis_impact_wall->integer;
    case WFX_C_IMPACT_FLESH:
        return cl_weaponfx_vis_impact_flesh && cl_weaponfx_vis_impact_flesh->integer;
    case WFX_C_EXPLOSION_VISUAL:
        return cl_weaponfx_vis_explosion_visual && cl_weaponfx_vis_explosion_visual->integer;
    case WFX_C_EXPLOSION_PARTICLES:
        return cl_weaponfx_vis_explosion_particles && cl_weaponfx_vis_explosion_particles->integer;
    case WFX_C_EXPLOSION_LIGHT:
        return cl_weaponfx_vis_explosion_light && cl_weaponfx_vis_explosion_light->integer;
    case WFX_C_HIT_MARKERS:
        return cl_weaponfx_vis_hit_markers && cl_weaponfx_vis_hit_markers->integer;
    }
    return true;
}

bool WFX_Visible(wfx_source_t src, wfx_component_t comp)
{
    /* Master off → WFX layer is neutral (legacy behavior). */
    if (!cl_weaponfx_vis_enable || !cl_weaponfx_vis_enable->integer)
        return true;
    if (!wfx_source_allowed(src))
        return false;
    return wfx_component_allowed(comp);
}

wfx_server_decision_t WFX_DecideServerOwn(wfx_component_t comp)
{
    /* Master off → legacy: caller should use its existing suppress path. */
    if (!cl_weaponfx_vis_enable || !cl_weaponfx_vis_enable->integer)
        return WFX_SERVER_SUPPRESS;

    if (!wfx_source_allowed(WFX_SRC_OWN_SERVER) || !wfx_component_allowed(comp))
        return WFX_SERVER_HIDE;

    /* Predicted allowed AND component allowed → predicted is drawing it,
     * so the server duplicate must be suppressed. */
    if (wfx_source_allowed(WFX_SRC_OWN_PREDICTED) && wfx_component_allowed(comp))
        return WFX_SERVER_SUPPRESS;

    /* Predicted hidden by WFX → let the server copy through. */
    return WFX_SERVER_DRAW;
}

bool WFX_AllowServer(bool is_own, wfx_component_t comp)
{
    if (is_own)
        return WFX_DecideServerOwn(comp) == WFX_SERVER_DRAW;
    return WFX_Visible(WFX_SRC_OTHER, comp);
}

wfx_te_action_t WFX_ClassifyTE(bool is_own, wfx_component_t comp)
{
    if (is_own) {
        switch (WFX_DecideServerOwn(comp)) {
        case WFX_SERVER_SUPPRESS: return WFX_TE_SKIP;        /* dup of predicted — skip all */
        case WFX_SERVER_HIDE:     return WFX_TE_SOUND_ONLY;  /* user hid visual */
        case WFX_SERVER_DRAW:     return WFX_TE_DRAW;        /* predicted hidden, draw server */
        }
        return WFX_TE_DRAW;
    }
    if (WFX_Visible(WFX_SRC_OTHER, comp))
        return WFX_TE_DRAW;
    return WFX_TE_SOUND_ONLY;
}

static const char *wfx_bool_str(const cvar_t *v)
{
    if (!v) return "?";
    return v->integer ? "on" : "off";
}

static void WFX_Info_f(void)
{
    Com_Printf("--- Q2PRO-X Weapon effects / Visibility filter ---\n");
    Com_Printf("cl_weaponfx_vis_enable:               %s\n", wfx_bool_str(cl_weaponfx_vis_enable));
    if (!cl_weaponfx_vis_enable->integer) {
        Com_Printf("  (master off — WFX layer is neutral, legacy cvars only)\n");
    }
    Com_Printf("Sources:\n");
    Com_Printf("  cl_weaponfx_vis_own_predicted:      %s\n", wfx_bool_str(cl_weaponfx_vis_own_predicted));
    Com_Printf("  cl_weaponfx_vis_own_server:         %s\n", wfx_bool_str(cl_weaponfx_vis_own_server));
    Com_Printf("  cl_weaponfx_vis_other:              %s\n", wfx_bool_str(cl_weaponfx_vis_other));
    Com_Printf("Components:\n");
    Com_Printf("  cl_weaponfx_vis_muzzle:             %s\n", wfx_bool_str(cl_weaponfx_vis_muzzle));
    Com_Printf("  cl_weaponfx_vis_muzzle_light:       %s\n", wfx_bool_str(cl_weaponfx_vis_muzzle_light));
    Com_Printf("  cl_weaponfx_vis_hitscan:            %s\n", wfx_bool_str(cl_weaponfx_vis_hitscan));
    Com_Printf("  cl_weaponfx_vis_projectiles:        %s\n", wfx_bool_str(cl_weaponfx_vis_projectiles));
    Com_Printf("  cl_weaponfx_vis_trails:             %s\n", wfx_bool_str(cl_weaponfx_vis_trails));
    Com_Printf("  cl_weaponfx_vis_impact_wall:        %s\n", wfx_bool_str(cl_weaponfx_vis_impact_wall));
    Com_Printf("  cl_weaponfx_vis_impact_flesh:       %s\n", wfx_bool_str(cl_weaponfx_vis_impact_flesh));
    Com_Printf("  cl_weaponfx_vis_explosion_visual:   %s\n", wfx_bool_str(cl_weaponfx_vis_explosion_visual));
    Com_Printf("  cl_weaponfx_vis_explosion_particles:%s\n", wfx_bool_str(cl_weaponfx_vis_explosion_particles));
    Com_Printf("  cl_weaponfx_vis_explosion_light:    %s\n", wfx_bool_str(cl_weaponfx_vis_explosion_light));
    Com_Printf("  cl_weaponfx_vis_hit_markers:        %s\n", wfx_bool_str(cl_weaponfx_vis_hit_markers));
    Com_Printf("Legacy gates still in effect (AND'd after WFX):\n");
    Com_Printf("  cl_muzzleflashes, cl_disable_particles, cl_disable_explosions,\n");
    Com_Printf("  cl_dlight_hacks, cl_hit_markers, cl_railtrail_*, gl_dynamic\n");
    Com_Printf("Notes:\n");
    Com_Printf("  - WFX is visual-only. Weapon sounds are not affected.\n");
    Com_Printf("  - Predicted OFF + Server ON => server copy passes through (no suppression).\n");
    Com_Printf("  - Admission gate / suppress-bail / 0.98+ predict policy is untouched.\n");
}

void WFX_Init(void)
{
    cl_weaponfx_vis_enable            = Cvar_Get("cl_weaponfx_vis_enable",            "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_own_predicted     = Cvar_Get("cl_weaponfx_vis_own_predicted",     "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_own_server        = Cvar_Get("cl_weaponfx_vis_own_server",        "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_other             = Cvar_Get("cl_weaponfx_vis_other",             "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    cl_weaponfx_vis_muzzle            = Cvar_Get("cl_weaponfx_vis_muzzle",            "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_muzzle_light      = Cvar_Get("cl_weaponfx_vis_muzzle_light",      "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_hitscan           = Cvar_Get("cl_weaponfx_vis_hitscan",           "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_projectiles       = Cvar_Get("cl_weaponfx_vis_projectiles",       "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_trails            = Cvar_Get("cl_weaponfx_vis_trails",            "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_impact_wall       = Cvar_Get("cl_weaponfx_vis_impact_wall",       "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_impact_flesh      = Cvar_Get("cl_weaponfx_vis_impact_flesh",      "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_explosion_visual  = Cvar_Get("cl_weaponfx_vis_explosion_visual",  "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_explosion_particles = Cvar_Get("cl_weaponfx_vis_explosion_particles", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_explosion_light   = Cvar_Get("cl_weaponfx_vis_explosion_light",   "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_weaponfx_vis_hit_markers       = Cvar_Get("cl_weaponfx_vis_hit_markers",       "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_AddCommand("weaponfx_info", WFX_Info_f);
}
