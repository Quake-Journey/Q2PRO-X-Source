/*
 * ghost.c — client-side ghost projectile prediction for Q2PRO
 *
 * Immediately spawns visual-only ghosts when the player fires, hiding the
 * ~RTT-ms round-trip delay before real server effects appear.
 *
 * Supported weapons:
 *   Rocket launcher (cl_predict_rockets): flying ghost entity that tracks until
 *   the real server EF_ROCKET entity arrives and takes over.
 *
 *   Railgun (cl_predict_railgun): instant ghost rail beam drawn via the normal
 *   laser/particle systems; suppresses the duplicate TE_RAILTRAIL temp entity.
 *
 * Common design:
 *   - cl_predict_debug 1 disables suppression so both ghost and real are visible
 *   - Rising-edge detection prevents duplicate ghosts on held attack
 *   - Hard timeouts clean up ghosts if the server never confirms
 */

#include "client.h"
#include "client/opentdm_x.h"
#include "avfx_contact.h"

#include <float.h>
#include "ghost.h"
#include "sound/sound.h"
#include "weaponfx.h"
#include "avfx.h"
#include "common/cmodel.h"
#include <math.h>
#include <time.h>

/* Separate from cl_predict_debug: modes 1/2 intentionally alter dedup. */
static qhandle_t rocket_diag_file;
static unsigned rocket_diag_start, rocket_diag_flush, rocket_diag_events;
static size_t rocket_diag_bytes;
static char rocket_diag_path[MAX_OSPATH];

bool RocketDiag_Enabled(void) { return rocket_diag_file != 0; }

void RocketDiag_Stop(void)
{
    if (!rocket_diag_file)
        return;
    FS_FPrintf(rocket_diag_file, "END events=%u bytes=%zu\n",
               rocket_diag_events, rocket_diag_bytes);
    FS_CloseFile(rocket_diag_file);
    rocket_diag_file = 0;
    Com_Printf("rocketdiag: saved %s\n", rocket_diag_path);
}

void RocketDiag_Log(const char *event, const char *format, ...)
{
    char detail[1536];
    va_list ap;
    if (!rocket_diag_file)
        return;
    if (rocket_diag_events >= 100000 || rocket_diag_bytes >= 16 * 1024 * 1024 ||
        cls.realtime - rocket_diag_start > 600000) {
        FS_FPrintf(rocket_diag_file, "LIMIT automatic stop\n");
        RocketDiag_Stop();
        return;
    }
    va_start(ap, format);
    Q_vsnprintf(detail, sizeof(detail), format, ap);
    va_end(ap);
    int written = FS_FPrintf(rocket_diag_file,
        "%u rt=%u ct=%d sf=%d %s %s\n", ++rocket_diag_events,
        cls.realtime, cl.time, cl.frame.number, event, detail);
    if (written < 0) {
        RocketDiag_Stop();
        Com_Printf("rocketdiag: write failed\n");
        return;
    }
    rocket_diag_bytes += written;
    if (cls.realtime - rocket_diag_flush >= 1000) {
        FS_Flush(rocket_diag_file);
        rocket_diag_flush = cls.realtime;
    }
}

static void rocket_diag_command(void)
{
    const char *action = Cmd_Argv(1);
    if (!strcmp(action, "stop")) { RocketDiag_Stop(); return; }
    if (!strcmp(action, "mark")) {
        RocketDiag_Log("MARK", "user-observed-duplicate");
        if (rocket_diag_file) FS_Flush(rocket_diag_file);
        return;
    }
    if (strcmp(action, "start")) {
        Com_Printf("rocketdiag start | mark | stop; active=%d path=%s\n",
                   !!rocket_diag_file, rocket_diag_path);
        return;
    }
    if (rocket_diag_file) {
        Com_Printf("rocketdiag: already recording %s\n", rocket_diag_path);
        return;
    }
    char name[96], stamp[32];
    time_t now = time(NULL);
    struct tm *local = localtime(&now);
    if (!local) return;
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", local);
    Q_snprintf(name, sizeof(name), "rocketdiag-%s-%u", stamp, Sys_Milliseconds());
    rocket_diag_file = FS_EasyOpenFile(rocket_diag_path, sizeof(rocket_diag_path),
        FS_MODE_WRITE | FS_FLAG_TEXT | FS_FLAG_EXCL | FS_PATH_BASE,
        "logs/", name, ".log");
    if (!rocket_diag_file) return;
    rocket_diag_start = rocket_diag_flush = cls.realtime;
    rocket_diag_events = 0;
    rocket_diag_bytes = 0;
    RocketDiag_Log("START", "version=%s demo=%d limit=10min/16MiB/100000events",
                   VERSION, !!cls.demo.playback);
    const char *names[] = { "cl_predict_weapons_enable", "cl_predict_rockets",
        "cl_predict_rockets_explosion", "cl_predict_debug", "cl_predict_ping_min_ms",
        "cl_predict_ping_dwell_sec", "cl_async", "cl_maxfps", "cl_maxpackets",
        "s_enable", "s_volume", "al_eax", "al_eax_occlusion", "al_reverb_gain",
        "al_reverb_delay", "al_reverb_decay", "al_reverb_early", "al_reverb_late",
        "cl_disable_particles", "cl_disable_explosions", "hand", "cl_gun" };
    for (size_t i = 0; i < q_countof(names); i++) {
        cvar_t *cv = Cvar_FindVar(names[i]);
        if (cv) RocketDiag_Log("CVAR", "%s=%s", names[i], cv->string);
    }
    FS_Flush(rocket_diag_file);
    Com_Printf("rocketdiag: recording %s (prediction settings unchanged)\n", rocket_diag_path);
}

/* =========================================================================
 * Shared CVARs / state
 * ========================================================================= */

static cvar_t  *cl_predict_rockets;
static cvar_t  *cl_predict_railgun;
static cvar_t  *cl_predict_rockets_explosion;
cvar_t         *cl_predict_debug;      /* exported so tent.c can read it */

/* Adaptive ping gate cvars (weapon-predict admission only) */
static cvar_t  *cl_predict_weapons_enable;   /* master switch: 0 = whole system off */
static cvar_t  *cl_predict_ping_min_ms;
static cvar_t  *cl_predict_ping_dwell_sec;

/*
 * Adaptive ping gate — two-layer state.
 *
 * ghost_ping_gate_base_open: pure ping gate driven by the dwell machine.
 *   Tracks whether measured ping has held above/below cl_predict_ping_min_ms
 *   for cl_predict_ping_dwell_sec.  Runs unconditionally — independent of
 *   cl_predict_weapons_enable.  Used directly by player predict (which must
 *   remain operational even when the weapon master is off).
 *
 * ghost_ping_gate_open: derived each frame as
 *   cl_predict_weapons_enable && ghost_ping_gate_base_open.
 *   Used for weapon-predict admissions via ghost_weapon_predict_enabled().
 *
 * ghost_ping_candidate_start: realtime (ms) when the current candidate
 *   transition period began on the BASE gate; 0 = no candidate active.
 *   Direction is implicit from ghost_ping_gate_base_open.
 */
static bool     ghost_ping_gate_base_open;   /* pure ping gate, no master */
static bool     ghost_ping_gate_open;        /* master && base — weapons only */
static unsigned ghost_ping_candidate_start;

static bool     prev_attacking;        /* rising-edge state (shared — one weapon active) */

/* Part A1: local alive-state tracking for death/respawn lifecycle reset. */
static bool     ghost_was_alive;       /* true when local player was alive last frame */

/* Forward declarations — defined in PREDICTED GUN ANIMATION section below */
static void ghost_start_gun_anim(void);

/* Beta 0.96 alexj/proto follow-up — forward decls for helpers referenced
 * from the Ghost_TryHandoff / Ghost_ShouldSuppress / per-weapon spawn
 * bodies above their definitions. */
static void ghost_hb_try_handoff(const centity_state_t *state);
static void ghost_projectile_forget_entity(int entnum);
static bool ghost_hb_bolt_should_suppress(int entnum, const vec3_t origin);
static void ghost_note_ammo_usage(int cost);

/* OpenTDM publishes its match phase in CS_GENERAL+6.  The timeout text in
 * CS_GENERAL+5 is not itself an active-state bit: OpenTDM leaves the last
 * text there after a timeout.  The playerstate pair below is the live
 * protocol signal (the same contract used by live_item_timers.c). */
#define GHOST_TDM_TIMEOUT_STAT       25
#define GHOST_TDM_STATUS_STAT        26

typedef enum {
    GHOST_FIRE_ALLOWED = 0,
    GHOST_FIRE_BLOCK_COUNTDOWN,
    GHOST_FIRE_BLOCK_TIMEOUT,
    GHOST_FIRE_BLOCK_OTX_PAUSE,
} ghost_fire_block_t;

static bool ghost_fire_was_blocked;
/* A held +attack crossing a blocked OpenTDM phase is not a normal input
 * edge.  Keep a one-shot resume edge alive until a prediction is actually
 * admitted (or the player releases attack), so an ACTIVATE/switch frame on
 * the first post-Countdown snapshot cannot consume the only valid shot. */
static bool ghost_fire_resume_pending;

static void ghost_fire_admitted_(void)
{
    ghost_fire_resume_pending = false;
}

static bool ghost_is_opentdm_(void)
{
    return !Q_stricmp(cl.gamedir, "opentdm") ||
           !Q_stricmp(cl.gamedir, "opentdm-x");
}

/* Pure policy seam kept separate from the live configstring adapter so the
 * exact allow/block matrix can be compiled and tested without a renderer or
 * a server.  Unknown mods and unknown/empty states remain permissive. */
static ghost_fire_block_t ghost_fire_block_values_(bool opentdm,
    const char *status, bool timeout_active, bool otx_paused)
{
    if (!opentdm)
        return GHOST_FIRE_ALLOWED;
    if (status && !Q_stricmp(status, "Countdown"))
        return GHOST_FIRE_BLOCK_COUNTDOWN;
    if (timeout_active)
        return GHOST_FIRE_BLOCK_TIMEOUT;
    if (otx_paused)
        return GHOST_FIRE_BLOCK_OTX_PAUSE;
    return GHOST_FIRE_ALLOWED;
}

static ghost_fire_block_t ghost_fire_block_reason_(void)
{
    if (!ghost_is_opentdm_())
        return GHOST_FIRE_ALLOWED;

    int timeout_cs = cl.csr.general + 5;
    int status_cs = cl.csr.general + 6;
    const char *status = (status_cs >= 0 && status_cs < cl.csr.end)
                       ? cl.configstrings[status_cs] : "";
    bool timeout_active =
        cl.frame.ps.stats[GHOST_TDM_TIMEOUT_STAT] == timeout_cs &&
        cl.frame.ps.stats[GHOST_TDM_STATUS_STAT] == status_cs;
    bool otx_paused = false;
    q2px_otx_state_t otx;

    /* Standard OpenTDM has no OTX3 state.  OpenTDM-X publishes the exact
     * otx_paused setting through its checksummed control snapshot. */
    if (!Q_stricmp(cl.gamedir, "opentdm-x") && CL_OTX_GetState(&otx))
        otx_paused = otx.config.paused != 0;

    return ghost_fire_block_values_(true, status, timeout_active, otx_paused);
}

static const char *ghost_fire_block_name_(ghost_fire_block_t reason)
{
    switch (reason) {
    case GHOST_FIRE_BLOCK_COUNTDOWN: return "countdown";
    case GHOST_FIRE_BLOCK_TIMEOUT:   return "timeout";
    case GHOST_FIRE_BLOCK_OTX_PAUSE: return "otx_pause";
    default:                         return "allowed";
    }
}

/* =========================================================================
 * Central weapon-class resolver
 *
 * Replaces per-weapon ghost_weapon_is_*() checks that depended on
 * cl.frame.ps.gunindex. That dependency broke under cl_gun 0 / cl_gun 1
 * with info_hand 2, where the server stops sending gunindex (CLS_NOGUN),
 * leaving the value frozen on the previously visible weapon.
 *
 * Resolution layers (in priority order):
 *   1. Player entity attached weapon model (modelindex2 of local player)
 *      — works regardless of gun visibility transport
 *   2. View-gun model (ps.gunindex)
 *      — only when ghost_view_gun_trustworthy() returns true
 *   3. Sticky cache from last successful resolution
 *      — short-lived, invalidated on cl_gun/info_hand change
 *
 * If no source produces a confident answer, return GW_UNKNOWN — caller MUST
 * skip predicted fire (better to miss one than predict wrong weapon).
 * ========================================================================= */

typedef enum {
    GW_UNKNOWN = 0,
    GW_BLASTER,
    GW_SHOTGUN,
    GW_SUPER_SHOTGUN,
    GW_MACHINEGUN,
    GW_CHAINGUN,
    GW_GRENADES,        /* hand grenade */
    GW_GRENADE_LAUNCHER,
    GW_ROCKET_LAUNCHER,
    GW_HYPERBLASTER,
    GW_RAILGUN,
    GW_BFG,
} ghost_weapon_class_t;

typedef enum {
    GW_SRC_NONE = 0,
    GW_SRC_PLAYER_ENT,
    GW_SRC_VIEW_GUN,
    GW_SRC_STICKY,
} ghost_weapon_source_t;

static ghost_weapon_class_t  sticky_class = GW_UNKNOWN;
static unsigned              sticky_time;
static int                   sticky_cl_gun_snapshot = INT_MIN;
static int                   sticky_info_hand_snapshot = INT_MIN;

#define GHOST_STICKY_LIFETIME_MS  600  /* short bridge across visibility transitions */

/* =========================================================================
 * Vanilla weapon metadata table (Option E — metadata-driven phase gate)
 *
 * Replaces the old timeout-based weapon-switch latch. Contains the
 * minimal Weapon_Generic() frame constants needed to answer:
 *   - Is this weapon still in ACTIVATE (weapon-up)? → block ghost fire
 *   - Is this a continuous-fire weapon? → deferred switch, not disruptive
 *   - Does this weapon reject switch while +attack is held? → don't
 *     clear prediction state on switch intent
 *
 * Frame values from vanilla Q2 baseq2/p_weapon.c Weapon_Generic() calls.
 * ========================================================================= */

typedef struct {
    ghost_weapon_class_t wclass;
    int     activate_last;      /* last frame of weapon-up animation */
    int     fire_last;          /* last frame of fire animation phase */
    int     idle_last;          /* last frame of idle animation */
    int     deactivate_last;    /* last frame of weapon-down animation */
    int     first_fire_frame;   /* first frame that actually fires */
    bool    continuous_fire;    /* loops fire frames while +attack held */
    bool    reject_switch;      /* server rejects switch while +attack held */
} ghost_weapon_meta_t;

static const ghost_weapon_meta_t ghost_weapon_meta[] = {
    /*                             act  fire idle deact 1st  cont reject */
    { GW_BLASTER,                   4,   8,  52,  55,   5, false, false },
    { GW_SHOTGUN,                   7,  18,  36,  39,   8, false, false },
    { GW_SUPER_SHOTGUN,             6,  17,  57,  61,   7, false, false },
    { GW_MACHINEGUN,                3,   5,  45,  49,   4,  true,  true },
    { GW_CHAINGUN,                  4,  31,  61,  64,   5,  true,  true },
    { GW_GRENADE_LAUNCHER,          5,  16,  59,  64,   6, false, false },
    { GW_ROCKET_LAUNCHER,           4,  12,  50,  54,   5, false, false },
    { GW_HYPERBLASTER,              5,  20,  49,  53,   6,  true, false },
    { GW_RAILGUN,                   3,  18,  56,  61,   4, false, false },
    { GW_BFG,                       8,  32,  55,  58,   9, false, false },
};

#define GHOST_NUM_WEAPON_META  (sizeof(ghost_weapon_meta) / sizeof(ghost_weapon_meta[0]))

static const ghost_weapon_meta_t *ghost_get_meta(ghost_weapon_class_t wc)
{
    for (int i = 0; i < (int)GHOST_NUM_WEAPON_META; i++) {
        if (ghost_weapon_meta[i].wclass == wc)
            return &ghost_weapon_meta[i];
    }
    return NULL;
}

/* =========================================================================
 * Weapon-switch intent + phase gate (Option E architecture)
 *
 * When the player requests a weapon switch (use <weapon>, weapnext,
 * weapprev), the ghost predictor records a switch intent. Fire
 * prediction is blocked until the new weapon is confirmed via
 * authoritative weapon-class change, OR the switch is detected as
 * rejected (weapon returns to idle with same class).
 *
 * No timeout — the authoritative state drives all decisions.
 *
 * Additionally, ghost fire and gun animation are blocked while the
 * authoritative gunframe is in the ACTIVATE phase (gunframe <=
 * activate_last), preventing "instant fire on weapon-up".
 *
 * For continuous-fire weapons that reject switch while +attack held
 * (MG/CG), the switch intent is DEFERRED — current prediction
 * continues undisturbed until the weapon actually enters switch.
 * ========================================================================= */

static bool                  ghost_switch_pending;
static unsigned              ghost_switch_intent_time;    /* cls.realtime when intent was set */
static ghost_weapon_class_t  ghost_switch_old_class;
static ghost_weapon_class_t  ghost_switch_target_class;  /* GW_UNKNOWN for weapnext/weapprev */
static bool                  ghost_switch_deferred;       /* true for MG/CG while +attack held */

static ghost_weapon_class_t classify_model_name(const char *name)
{
    if (!name || !name[0])
        return GW_UNKNOWN;

    /* Order matters: longer/more-specific substrings first */
    /* Super shotgun */
    if (strstr(name, "shotg2")  || strstr(name, "sshotg") || strstr(name, "sshotgun")
        || strstr(name, "w_sshotgun"))
        return GW_SUPER_SHOTGUN;
    /* Regular shotgun (after SSG ruled out) */
    if (strstr(name, "shotg")   || strstr(name, "shotgun") || strstr(name, "w_shotgun"))
        return GW_SHOTGUN;
    /* Machine gun (must be before chaingun "machn"/"machine" check) */
    if (strstr(name, "v_machn") || strstr(name, "w_machinegun"))
        return GW_MACHINEGUN;
    /* Chain gun */
    if (strstr(name, "v_chain") || strstr(name, "w_chaingun"))
        return GW_CHAINGUN;
    /* Hyperblaster — check before "blast" */
    if (strstr(name, "hyperb")  || strstr(name, "v_hblast") || strstr(name, "w_hyperblaster"))
        return GW_HYPERBLASTER;
    /* Hand grenades */
    if (strstr(name, "v_handgr") || strstr(name, "handgrenade") || strstr(name, "a_grenades"))
        return GW_GRENADES;
    /* Grenade launcher */
    if (strstr(name, "v_launch") || strstr(name, "v_grenl") || strstr(name, "w_glauncher"))
        return GW_GRENADE_LAUNCHER;
    /* Rocket launcher */
    if (strstr(name, "v_rocket") || strstr(name, "w_rl") || strstr(name, "w_rlauncher"))
        return GW_ROCKET_LAUNCHER;
    /* Railgun */
    if (strstr(name, "v_rail")   || strstr(name, "w_railgun"))
        return GW_RAILGUN;
    /* BFG */
    if (strstr(name, "v_bfg")    || strstr(name, "w_bfg"))
        return GW_BFG;
    /* Blaster — check last (broadest) */
    if (strstr(name, "v_blast")  || strstr(name, "w_blaster"))
        return GW_BLASTER;
    return GW_UNKNOWN;
}

/* Decode the local player's attached weapon model name and return its class.
 *
 * Mirrors the renderer logic in entities.c:
 *   modelindex2 == MODELINDEX_PLAYER → custom player weapon attachment
 *     player_slot  = skinnum & 0xff
 *     weapon_index = skinnum >> 8 (masked to 0xff if extended protocol)
 *     attached weapon filename = cl.weaponModels[weapon_index]
 *
 * Important: this resolver does NOT depend on cl.weaponModels[] / cl_vwep.
 * It walks the underlying '#'-prefixed configstrings directly so hidden-gun
 * weapon prediction stays robust even when vwep rendering is disabled.
 *
 * If modelindex2 is some non-player direct model, fall back to direct
 * configstring classification.
 *
 * Output buffer (up to MAX_QPATH) receives the resolved name for debug.
 */
static ghost_weapon_class_t resolve_class_from_player_ent_ex(char *out_name, size_t out_size)
{
    /* Ghost prediction is local-player specific; CL_ResolveVwepNameForSlot
     * is 0-based so cl.frame.clientNum maps directly. The shared resolver
     * handles both MODELINDEX_PLAYER vwep slots and direct-model
     * attachments and writes the canonical filename into out_name. */
    char name_buf[MAX_QPATH];
    if (!CL_ResolveVwepNameForSlot(cl.frame.clientNum, name_buf, sizeof(name_buf))) {
        if (out_name && out_size)
            out_name[0] = '\0';
        return GW_UNKNOWN;
    }
    if (out_name && out_size)
        Q_strlcpy(out_name, name_buf, out_size);
    return classify_model_name(name_buf);
}

static ghost_weapon_class_t resolve_class_from_player_ent(void)
{
    return resolve_class_from_player_ent_ex(NULL, 0);
}

static ghost_weapon_class_t resolve_class_from_view_gun(void)
{
    int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
    if (!gun_ci)
        return GW_UNKNOWN;
    const char *name = cl.configstrings[cl.csr.models + gun_ci];
    return classify_model_name(name);
}

/* True if ps.gunindex is trustworthy (server still sends gunindex updates).
 * Heuristic: cl_gun 2/3 always sends; cl_gun 1 sends unless info_hand=2;
 * cl_gun 0 never sends. */
static bool ghost_view_gun_trustworthy(void)
{
    cvar_t *cl_gun = Cvar_FindVar("cl_gun");
    cvar_t *info_hand = Cvar_FindVar("hand");
    int g = cl_gun ? cl_gun->integer : 1;
    int h = info_hand ? info_hand->integer : 0;
    if (g == 2 || g == 3)
        return true;
    if (g == 1 && h != 2)
        return true;
    return false;
}

static void ghost_invalidate_sticky_if_settings_changed(void)
{
    cvar_t *cl_gun = Cvar_FindVar("cl_gun");
    cvar_t *info_hand = Cvar_FindVar("hand");
    int g = cl_gun ? cl_gun->integer : 1;
    int h = info_hand ? info_hand->integer : 0;
    if (g != sticky_cl_gun_snapshot || h != sticky_info_hand_snapshot) {
        sticky_class = GW_UNKNOWN;
        sticky_time = 0;
        sticky_cl_gun_snapshot = g;
        sticky_info_hand_snapshot = h;
    }
}

/* Resolve the current local weapon class. Returns GW_UNKNOWN if no source
 * is confident. Updates sticky cache on success.
 * Optionally returns which source produced the answer (for debug). */
static ghost_weapon_class_t ghost_resolve_weapon(ghost_weapon_source_t *out_src)
{
    ghost_invalidate_sticky_if_settings_changed();

    /* Layer 1: player entity attached weapon */
    ghost_weapon_class_t c = resolve_class_from_player_ent();
    if (c != GW_UNKNOWN) {
        sticky_class = c;
        sticky_time = cls.realtime;
        if (out_src) *out_src = GW_SRC_PLAYER_ENT;
        return c;
    }

    /* Layer 2: view gun (only if trustworthy) */
    if (ghost_view_gun_trustworthy()) {
        c = resolve_class_from_view_gun();
        if (c != GW_UNKNOWN) {
            sticky_class = c;
            sticky_time = cls.realtime;
            if (out_src) *out_src = GW_SRC_VIEW_GUN;
            return c;
        }
    }

    /* Layer 3: short-lived sticky cache */
    if (sticky_class != GW_UNKNOWN && sticky_time &&
        cls.realtime - sticky_time < GHOST_STICKY_LIFETIME_MS) {
        if (out_src) *out_src = GW_SRC_STICKY;
        return sticky_class;
    }

    if (out_src) *out_src = GW_SRC_NONE;
    return GW_UNKNOWN;
}

static const char *ghost_class_name(ghost_weapon_class_t c)
{
    switch (c) {
    case GW_BLASTER:          return "blaster";
    case GW_SHOTGUN:          return "shotgun";
    case GW_SUPER_SHOTGUN:    return "super_shotgun";
    case GW_MACHINEGUN:       return "machinegun";
    case GW_CHAINGUN:         return "chaingun";
    case GW_GRENADES:         return "hand_grenades";
    case GW_GRENADE_LAUNCHER: return "grenade_launcher";
    case GW_ROCKET_LAUNCHER:  return "rocket_launcher";
    case GW_HYPERBLASTER:     return "hyperblaster";
    case GW_RAILGUN:          return "railgun";
    case GW_BFG:              return "bfg";
    default:                  return "unknown";
    }
}

static const char *ghost_source_name(ghost_weapon_source_t s)
{
    switch (s) {
    case GW_SRC_PLAYER_ENT: return "player_ent";
    case GW_SRC_VIEW_GUN:   return "view_gun";
    case GW_SRC_STICKY:     return "sticky";
    default:                return "none";
    }
}

/* =========================================================================
 * Weapon-switch latch helpers (AlexJ review 1, Part 1)
 * ========================================================================= */

/* Map a "use <arg>" item name to a ghost weapon class. Returns GW_UNKNOWN
 * for non-weapon items (armor, health, powerups, etc.), so only real
 * weapon switch intents trigger the latch. Case-insensitive. */
static ghost_weapon_class_t ghost_classify_use_arg(const char *arg)
{
    if (!arg || !arg[0])
        return GW_UNKNOWN;
    if (!Q_stricmp(arg, "Blaster"))           return GW_BLASTER;
    if (!Q_stricmp(arg, "Shotgun"))           return GW_SHOTGUN;
    if (!Q_stricmp(arg, "Super Shotgun"))     return GW_SUPER_SHOTGUN;
    if (!Q_stricmp(arg, "Machinegun"))        return GW_MACHINEGUN;
    if (!Q_stricmp(arg, "Chaingun"))          return GW_CHAINGUN;
    if (!Q_stricmp(arg, "Grenade Launcher"))  return GW_GRENADE_LAUNCHER;
    if (!Q_stricmp(arg, "Rocket Launcher"))   return GW_ROCKET_LAUNCHER;
    if (!Q_stricmp(arg, "HyperBlaster"))      return GW_HYPERBLASTER;
    if (!Q_stricmp(arg, "Railgun"))           return GW_RAILGUN;
    if (!Q_stricmp(arg, "BFG10K"))            return GW_BFG;
    if (!Q_stricmp(arg, "Grenades"))          return GW_GRENADES;
    return GW_UNKNOWN;
}

/* -------------------------------------------------------------------------
 * Authoritative fire-eligibility check (Option E, step 2).
 *
 * Returns true if the weapon is currently in a state where ghost fire
 * prediction and gun animation prediction are allowed. Returns false
 * during the ACTIVATE phase (weapon still coming up after a switch).
 *
 * Uses the authoritative ps.gunframe + weapon metadata. If the weapon
 * is unknown (mod/custom), returns true (permissive fallback — better
 * to predict than to silently dead-stop).
 * ----------------------------------------------------------------------- */
static bool ghost_fire_eligible(ghost_weapon_class_t wc)
{
    const ghost_weapon_meta_t *m = ghost_get_meta(wc);
    if (!m)
        return true;  /* unknown weapon — permissive fallback */

    int frame = cl.frame.ps.gunframe;

    /* During ACTIVATE (weapon-up): block fire + animation. */
    if (frame <= m->activate_last)
        return false;

    return true;
}

/* -------------------------------------------------------------------------
 * Switch intent (Option E, step 3).
 *
 * Records that the player requested a weapon switch. For single-shot
 * weapons: blocks ghost fire immediately until confirmation. For
 * continuous-fire weapons that reject switch while +attack held
 * (MG/CG): DEFERS the intent — current prediction continues
 * undisturbed until the weapon actually enters switch sequence.
 * ----------------------------------------------------------------------- */
void Ghost_OnWeaponSwitchIntent(const char *item_name)
{
    ghost_weapon_class_t target_class = GW_UNKNOWN;
    if (item_name) {
        target_class = ghost_classify_use_arg(item_name);
        if (target_class == GW_UNKNOWN)
            return;  /* not a weapon — don't latch */
    }

    ghost_weapon_class_t cur = ghost_resolve_weapon(NULL);

    /* If we're already on the target weapon, don't block. */
    if (target_class != GW_UNKNOWN && target_class == cur)
        return;

    /* Option E step 4: for continuous-fire weapons that reject switch
     * while +attack is held, DEFER the intent. Don't clear sticky
     * cache, don't clear animation state, don't block fire. The
     * intent will activate when the weapon actually enters switch
     * (detected by weapon class change in the tick function). */
    const ghost_weapon_meta_t *m = ghost_get_meta(cur);
    if (m && m->reject_switch && m->continuous_fire && prev_attacking) {
        ghost_switch_deferred     = true;
        ghost_switch_old_class    = cur;
        ghost_switch_target_class = target_class;
        if (cl_predict_debug && cl_predict_debug->integer >= 2)
            Com_Printf("SWITCH.deferred: old=%s (continuous+reject, +attack held)\n",
                       ghost_class_name(cur));
        return;
    }

    ghost_switch_pending      = true;
    ghost_switch_deferred     = false;
    ghost_switch_intent_time  = cls.realtime;
    ghost_switch_old_class    = cur;
    ghost_switch_target_class = target_class;

    /* Invalidate sticky cache so resolver doesn't keep returning old
     * weapon while server processes the switch. */
    sticky_class = GW_UNKNOWN;
    sticky_time  = 0;

    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("SWITCH.intent: old=%s target=%s\n",
                   ghost_class_name(cur),
                   target_class != GW_UNKNOWN ? ghost_class_name(target_class) : "?");
}

/* -------------------------------------------------------------------------
 * Switch tick (Option E, step 3 + step 6).
 *
 * Called at the top of Ghost_OnFireCmd each frame. Checks for:
 *   - Confirmation: authoritative weapon class changed to target
 *   - Rejection: same weapon returned to idle/ready state (switch
 *     was rejected by server, e.g. weapon unavailable)
 *   - Deferred activation: continuous-fire weapon stopped firing,
 *     now the deferred switch can take effect
 *
 * No timeout — authoritative state drives all decisions.
 * ----------------------------------------------------------------------- */
static void ghost_switch_tick(void)
{
    /* Handle deferred switch for MG/CG: if the player released +attack
     * (or the weapon class changed), activate the pending intent. */
    if (ghost_switch_deferred) {
        ghost_weapon_class_t cur = ghost_resolve_weapon(NULL);

        /* Weapon class changed → switch happened (e.g. ammo ran out and
         * server auto-switched, or user released +attack and server
         * processed the queued switch). Deferred intent is done. */
        if (cur != GW_UNKNOWN && cur != ghost_switch_old_class) {
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("SWITCH.deferred_done: now=%s\n", ghost_class_name(cur));
            ghost_switch_deferred = false;
            ghost_switch_pending  = false;
            return;
        }

        /* Player released attack → the server will now process the
         * queued switch. Activate the intent as a real pending block. */
        if (!prev_attacking) {
            ghost_switch_pending     = true;
            ghost_switch_deferred    = false;
            ghost_switch_intent_time = cls.realtime;
            sticky_class = GW_UNKNOWN;
            sticky_time  = 0;
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("SWITCH.deferred_activate: +attack released\n");
        }
    }

    if (!ghost_switch_pending)
        return;

    /* Confirmation: resolved weapon class changed. */
    ghost_weapon_class_t cur = ghost_resolve_weapon(NULL);

    if (ghost_switch_target_class != GW_UNKNOWN) {
        if (cur == ghost_switch_target_class ||
            (cur != GW_UNKNOWN && cur != ghost_switch_old_class)) {
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("SWITCH.confirm: now=%s\n", ghost_class_name(cur));
            ghost_switch_pending = false;
            return;
        }
    } else {
        if (cur != GW_UNKNOWN && cur != ghost_switch_old_class) {
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("SWITCH.confirm: now=%s\n", ghost_class_name(cur));
            ghost_switch_pending = false;
            return;
        }
    }

    /* Rejected-switch detection (Option E, step 6): if the weapon
     * class hasn't changed AND the weapon has returned to an idle-
     * capable frame range, the server rejected the switch (e.g.
     * weapon not in inventory). Clear the pending block so fire
     * prediction resumes for the same weapon.
     *
     * IMPORTANT: only check after enough time for the server to have
     * actually processed the switch. Without this gate, the check
     * fires prematurely when the weapon's post-fire animation enters
     * idle range naturally (e.g. railgun frame 19 at ~1800ms) BEFORE
     * the server has processed the queued switch command on its
     * pause frames. A 3-second gate ensures the full post-fire +
     * idle transition has definitely completed. */
#define GHOST_SWITCH_REJECT_MIN_MS  3000
    if (cur == ghost_switch_old_class && cur != GW_UNKNOWN &&
        cls.realtime - ghost_switch_intent_time >= GHOST_SWITCH_REJECT_MIN_MS) {
        const ghost_weapon_meta_t *m = ghost_get_meta(cur);
        if (m) {
            int frame = cl.frame.ps.gunframe;
            /* Weapon is in idle range after the minimum wait → rejected. */
            if (frame > m->fire_last && frame <= m->idle_last) {
                if (cl_predict_debug && cl_predict_debug->integer >= 2)
                    Com_Printf("SWITCH.rejected: %s frame=%d (idle range, %ums)\n",
                               ghost_class_name(cur), frame,
                               cls.realtime - ghost_switch_intent_time);
                ghost_switch_pending = false;
            }
        }
    }
}

/* =========================================================================
 * Hand-aware muzzle origin helper
 *
 * Mirrors the hand multiplier logic in tent.c (CL_AddPlayerBeams) so that
 * predicted ghost muzzle / trace origins land at the same position as the
 * server-confirmed view-weapon would.
 *
 * Logic:
 *   cl_gun 3       → -1 (forced left)
 *   cl_gun 2       →  1 (forced right)
 *   info_hand 2    →  0 (centered, plus -1 z adjust to match player-beam path)
 *   info_hand 1    → -1 (left)
 *   default        →  1 (right)
 *
 * Output: out_muzzle = base + forward*fwd + (hand_mult * right)*right + up*up_off
 *         + centered_z_adjust if applicable
 * ========================================================================= */

/* Return the hand multiplier that matches the SERVER's P_ProjectSource():
 *   hand 0 (RIGHT_HANDED) → +1 (normal right offset)
 *   hand 1 (LEFT_HANDED)  → -1 (right offset inverted)
 *   hand 2 (CENTER_HANDED)→  0 (right offset zeroed)
 *
 * IMPORTANT: cl_gun is NOT used here. cl_gun controls where the
 * view-weapon MODEL is rendered on screen; it does NOT affect the
 * server's projectile spawn origin. The server reads only the `hand`
 * userinfo variable in P_ProjectSource(). Using cl_gun here caused
 * `cl_gun 2 + hand 2` to produce ghost bolts from the right side
 * when the server fires from center (AlexJ review 1, Failure 5). */
static float ghost_get_hand_multiplier(void)
{
    cvar_t *info_hand = Cvar_FindVar("hand");
    int h = info_hand ? info_hand->integer : 0;
    if (h == 2) return  0.0f;  /* CENTER_HANDED */
    if (h == 1) return -1.0f;  /* LEFT_HANDED */
    return 1.0f;               /* RIGHT_HANDED (default) */
}

/* Compute hand-aware predicted muzzle origin.
 * base:          starting world position (e.g. cl.predicted_origin + viewoffset)
 * forward/right/up: angle vectors from cl.predicted_angles
 * fwd_off:       forward offset (always applied as-is)
 * right_off:     right offset (multiplied by hand multiplier)
 * up_off:        up offset (always applied; centered hand also gets -1 extra)
 * out_muzzle:    result */
/* Compute hand-aware predicted muzzle origin.
 *
 * Matches the server's G_ProjectSource() formula exactly:
 *   result = point + forward * fwd_off + right * (hand * right_off)
 *   result[2] += up_off
 *
 * IMPORTANT: up_off is a RAW Z-AXIS addition, NOT a projection along
 * the viewangle up vector. The server's G_ProjectSource adds distance[2]
 * directly to result[2]. Using VectorMA(out, up_off, up, out) would
 * project along the view's up vector, producing a different position
 * when looking up/down and causing the ghost bolt to spawn at a
 * different Z than the server bolt → visible double stream. */
static void ghost_compute_muzzle(vec3_t out_muzzle,
                                 const vec3_t base,
                                 const vec3_t forward,
                                 const vec3_t right,
                                 const vec3_t up,
                                 float fwd_off,
                                 float right_off,
                                 float up_off)
{
    float hand = ghost_get_hand_multiplier();
    VectorCopy(base, out_muzzle);
    VectorMA(out_muzzle, fwd_off,         forward, out_muzzle);
    VectorMA(out_muzzle, hand * right_off, right,  out_muzzle);
    /* Raw Z addition — matches server's G_ProjectSource(). */
    out_muzzle[2] += up_off;
    /* Centered hand gets the same small -1 z adjust as the player beam path */
    if (hand == 0.0f)
        out_muzzle[2] -= 1.0f;
}

/* =========================================================================
 * ROCKET GHOST
 * =========================================================================
 *
 * Fire sequence:
 *   1. Rising edge of attack + weapon = RL → ghost spawned at muzzle
 *   2. Ghost_Update() moves it each render frame at GHOST_ROCKET_SPEED
 *   3. Ghost_AddToScene() renders model + dlight every frame
 *   4. Ghost_TryHandoff(): new EF_ROCKET entity → match by direction + spawn
 *      proximity; saves handoff_entnum, does NOT kill ghost yet
 *   5. Ghost_ShouldSuppress(): real entity suppressed by entity number while
 *      ghost is alive; ghost lives GHOST_SUPPRESS_LINGER ms after handoff
 * ========================================================================= */

#define MAX_GHOSTS              8
#define GHOST_ROCKET_SPEED  650.0f
#define GHOST_TIMEOUT_MS    2000        /* ghost lives this long regardless */
#define GHOST_HANDOFF_DIST  256.0f
#define GHOST_HANDOFF_TIME  800         /* ms: match window for TryHandoff */
/*
 * Per-weapon minimum intervals between ghost spawns.
 * Derived from Weapon_Generic frame counts × BASE_FRAMETIME (100ms at 10Hz):
 *   RL:   Weapon_Generic(4,12,...) — FIRE_FIRST=5, IDLE_FIRST+1=14 — 9 frames = 900ms
 *   Rail: Weapon_Generic(3,18,...) — FIRE_FIRST=4, IDLE_FIRST+1=20 — 16 frames = 1600ms
 *   SG:   Weapon_Generic(7,18,...) — FIRE_FIRST=8, IDLE_FIRST+1=20 — 12 frames = 1200ms
 *   SSG:  Weapon_Generic(6,17,...) — FIRE_FIRST=7, IDLE_FIRST+1=19 — 12 frames = 1200ms
 * At higher server tick rates (e.g. 20Hz) these values are conservative, but
 * never too low — the ghost will never fire faster than the developers intended.
 */
#define GHOST_RL_INTERVAL   900         /* ms: RL cooldown at 10Hz */
#define GHOST_RAIL_INTERVAL 1600        /* ms: railgun cooldown at 10Hz */
#define GHOST_SG_INTERVAL   1200        /* ms: SG / SSG cooldown at 10Hz */
#define GHOST_CG_INTERVAL   100         /* ms: chaingun — 1 bullet per server frame */

/* Server rocket fire uses VectorSet(offset, 8, 8, viewheight - 8).
 * Our base already includes viewoffset (viewheight), so:
 * up = (viewheight - 8) - viewheight = -8. */
#define GHOST_MUZZLE_FORWARD     8.0f
#define GHOST_MUZZLE_RIGHT       8.0f
#define GHOST_MUZZLE_UP         -8.0f

typedef struct {
    bool        active;         /* true = still flying, renders ghost model */
    bool        suppressing;    /* true = still suppressing real entity (outlives active) */
    vec3_t      origin;
    vec3_t      prev_origin;
    vec3_t      spawn_origin;   /* muzzle pos at fire time (handoff matching) */
    vec3_t      velocity;
    unsigned    spawn_time;
    unsigned    last_update;
    int         handoff_entnum; /* matched server entity; 0 = not yet */
    /* predicted explosion — traced once at spawn time (BSP is static) */
    bool        has_hit;        /* BSP trace found a hit point */
    bool        exploded;       /* explosion effect already spawned */
    bool        server_impacted; /* authoritative impact consumed once */
    unsigned    impact_time;
    float       hit_dist_sq;    /* squared distance from spawn_origin to hit */
    vec3_t      hit_pos;        /* world position of predicted BSP impact */
    bool        hit_water;      /* impact point is underwater */
    /* Part 2: rocket trail state (mirrors centity_t trail fields). */
    int         trailcount;     /* diminishing trail emission rate (1024 → 100) */
    float       fx_residue;
    vec3_t      trail_origin;   /* previous frame's end position for trail segment */
    /* Q2PRO-X 1.6 PCE-1 — the identity of the local shot this window belongs
     * to.  Published by the ONE reconciliation Interface at the bottom of this
     * file; nothing outside ghost.c ever matches a shot. */
    uint32_t    shot_seq;
} ghost_t;

/* Q2PRO-X 1.6 PCE-1 — monotone identity of every admitted LOCAL shot. */
static uint32_t ghost_shot_sequence_;

static uint32_t ghost_next_shot_seq_(void)
{
    if (!++ghost_shot_sequence_)
        ghost_shot_sequence_ = 1;
    return ghost_shot_sequence_;
}

static ghost_t      ghosts[MAX_GHOSTS];
static qhandle_t    ghost_mod_rocket;
static qhandle_t    ghost_sfx_fire;
static qhandle_t    ghost_sfx_rocket_rack;
static unsigned     last_rocket_spawn;

static bool ghost_weapon_is_rl(void)
{
    return ghost_resolve_weapon(NULL) == GW_ROCKET_LAUNCHER;
}

/* Part A2: strict classifier for "is this server entity one of OUR local
 * rocket ghosts". Returns true only when local rocket prediction is on,
 * debug mode is off, we recently fired a local rocket, and the incoming
 * entity is spatially near one of our ghost spawn origins. Used by
 * entities.c to decide whether to call Ghost_ShouldSuppress() for
 * EF_ROCKET entities instead of always suppressing.
 *
 * Follow-up tightening (multiplayer isolation): takes `entnum` so the
 * post-handoff fast path can only accept the EXACT paired entity. The
 * earlier shape `if (g->handoff_entnum) return true;` was too broad — it
 * accepted any rocket as soon as some other local ghost was paired,
 * which let foreign rockets enter the local suppression path and
 * partially reintroduced the multiplayer-isolation regression that
 * Part A2/A2.4 was meant to fix. The pre-handoff spatial validation is
 * unchanged. */
bool Ghost_IsLocalRocketCandidate(int entnum, const vec3_t origin)
{
    if (!cl_predict_rockets || !cl_predict_rockets->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;
    /* If we have ANY suppressing ghost (paired or otherwise), it's
     * potentially ours regardless of last_rocket_spawn age. The
     * 2-second `last_rocket_spawn` cap was too aggressive for long
     * flights — at high ping the server rocket can still be flying
     * 2-3 seconds after spawn while the ghost has already exploded.
     * The per-ghost suppressing flag is the authoritative lifetime. */
    for (int i = 0; i < MAX_GHOSTS; i++) {
        const ghost_t *g = &ghosts[i];
        if (!g->active && !g->suppressing)
            continue;
        /* Authoritative post-handoff path: this exact server entity is
         * already paired to this ghost via handoff_entnum. Accept it
         * unconditionally regardless of spatial position — by impact
         * time the server entity may be far from both spawn and the
         * ghost's last position, but exact entnum match is definitive
         * and entity-specific. Foreign rockets cannot satisfy this. */
        if (entnum && g->handoff_entnum == entnum)
            return true;
        /* Pre-handoff: spatial check at spawn proximity. */
        if (Distance(origin, g->spawn_origin) < GHOST_HANDOFF_DIST)
            return true;
        /* Or near the ghost's current predicted position. */
        if (g->active && Distance(origin, g->origin) < GHOST_HANDOFF_DIST)
            return true;
    }
    return false;
}

/* Both event orders are possible: server physics ticks need not land after
 * the continuously integrated ghost. Match an unconsumed local shot near its
 * expected impact, never an arbitrary old explosion at the same wall. */
static bool ghost_projectile_impact_candidate(bool has_hit, bool server_impacted,
    bool rendered, unsigned impact_time, unsigned spawn_time, float hit_dist_sq,
    float speed, const vec3_t hit_pos, const vec3_t pos, float radius)
{
    if (!has_hit || server_impacted || DistanceSquared(hit_pos, pos) >= radius * radius)
        return false;
    if (rendered)
        return cls.realtime - impact_time <= 1000;
    float remaining = sqrtf(hit_dist_sq) * 1000.0f / speed
                    - (float)(cls.realtime - spawn_time);
    /* Two classic server ticks early; bounded delayed confirmation. */
    return remaining >= -1000.0f && remaining <= 200.0f;
}

/* A removed server entity must stop owning its numeric slot. The predicted
 * impact record itself survives briefly to reconcile a late TE independently. */
static bool ghost_projectile_entity_gone(int entnum)
{
    return entnum && cl.frame.valid &&
           cl_entities[entnum].serverframe != cl.frame.number;
}

static ghost_t *ghost_alloc(void)
{
    for (int i = 0; i < MAX_GHOSTS; i++) {
        if (!ghosts[i].active && !ghosts[i].suppressing &&
            (!ghosts[i].exploded || ghosts[i].server_impacted ||
             cls.realtime - ghosts[i].impact_time > 1000))
            return &ghosts[i];
    }
    ghost_t *oldest = &ghosts[0];
    for (int i = 1; i < MAX_GHOSTS; i++) {
        if (ghosts[i].spawn_time < oldest->spawn_time)
            oldest = &ghosts[i];
    }
    return oldest;
}

static void ghost_rocket_spawn(const vec3_t forward, const vec3_t right, const vec3_t up)
{
    ghost_fire_admitted_();
    vec3_t base, spawn_origin;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(spawn_origin, base, forward, right, up,
                         GHOST_MUZZLE_FORWARD,
                         GHOST_MUZZLE_RIGHT,
                         GHOST_MUZZLE_UP);

    vec3_t velocity;
    VectorScale(forward, GHOST_ROCKET_SPEED, velocity);

    ghost_t *g = ghost_alloc();
    RocketDiag_Log("GHOST_ALLOC", "slot=%d oldseq=%u active=%d suppressing=%d exploded=%d",
                   (int)(g - ghosts), g->shot_seq, g->active, g->suppressing, g->exploded);
    g->active           = true;
    g->suppressing      = true;
    g->shot_seq         = ghost_next_shot_seq_();
    g->spawn_time       = cls.realtime;
    g->last_update      = cls.realtime;
    g->handoff_entnum   = 0;
    g->has_hit          = false;
    g->exploded         = false;
    g->server_impacted  = false;
    g->impact_time      = 0;
    g->hit_water        = false;
    g->hit_dist_sq      = 0.0f;
    VectorCopy(spawn_origin, g->origin);
    VectorCopy(spawn_origin, g->prev_origin);
    VectorCopy(spawn_origin, g->spawn_origin);
    VectorCopy(velocity, g->velocity);
    /* Part 2: initialize rocket trail state — start at full density. */
    g->trailcount = 1024;
    g->fx_residue = 0;
    VectorCopy(spawn_origin, g->trail_origin);

    /* Trace full trajectory once at spawn — BSP is static, so the hit point
     * won't change.  Much more reliable than per-frame trace: no timing issues
     * with dt/prev_origin, and no risk of skipping thin walls. */
    if (cl_predict_rockets_explosion->integer && cl.bsp) {
        vec3_t trace_end;
        VectorMA(spawn_origin, 8192.0f, forward, trace_end);
        trace_t tr;
        CL_Trace(&tr, spawn_origin, trace_end, vec3_origin, vec3_origin, MASK_SHOT);
        if (tr.fraction < 1.0f) {
            VectorCopy(tr.endpos, g->hit_pos);
            g->hit_water   = !!(CM_PointContents(tr.endpos,
                                cl.bsp->nodes, cl.csr.extended) & MASK_WATER);
            g->hit_dist_sq = DistanceSquared(spawn_origin, tr.endpos);
            g->has_hit     = true;
        }
    }

    last_rocket_spawn = cls.realtime;
    RocketDiag_Log("GHOST_SPAWN", "seq=%u slot=%d pos=%.3f,%.3f,%.3f vel=%.1f,%.1f,%.1f hit=%d hitpos=%.3f,%.3f,%.3f",
        g->shot_seq, (int)(g - ghosts), ROCKET_DIAG_XYZ(g->origin), ROCKET_DIAG_XYZ(g->velocity),
        g->has_hit, ROCKET_DIAG_XYZ(g->hit_pos));
    ghost_start_gun_anim();

    CL_AddPredictedWeaponMuzzleFX(MFLASH_ROCKET,
        (const vec3_t) { GHOST_MUZZLE_FORWARD, GHOST_MUZZLE_RIGHT, GHOST_MUZZLE_UP },
        10.0f);

    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire: rocket t=%u\n", cls.realtime);
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, ghost_sfx_fire,
                 1.0f, ATTN_NORM, 0, WSG_ROCKETLAUNCHER);
    /* Match the complete server muzzle sound, including its delayed rack. */
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO, ghost_sfx_rocket_rack,
                 1.0f, ATTN_NORM, 0.1f, WSG_ROCKETLAUNCHER);

    ghost_note_ammo_usage(1);   /* rocket = 1 rocket per shot */
}

static void Ghost_Update(void)
{
    unsigned now = cls.realtime;

    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (ghost_projectile_entity_gone(g->handoff_entnum)) {
            g->suppressing = false;
            g->handoff_entnum = 0;
        }
        if (!g->active && !g->suppressing)
            continue;

        /* Timeout: extended when paired with a server entity. Without
         * extension, the ghost expires after 2s and the server rocket
         * (which lags ~RTT/2 behind) becomes visible BEHIND the ghost
         * near impact at high ping. With a paired handoff_entnum, the
         * pairing is authoritative — keep suppressing until the rocket
         * actually reaches its impact distance. */
        unsigned timeout = g->handoff_entnum ? 8000 : GHOST_TIMEOUT_MS;
        if (now - g->spawn_time > timeout) {
            RocketDiag_Log("GHOST_EXPIRE", "seq=%u ent=%d age=%u exploded=%d",
                           g->shot_seq, g->handoff_entnum, now - g->spawn_time, g->exploded);
            g->active      = false;
            g->suppressing = false;
            continue;
        }

        if (!g->active) {
            /* Already exploded — only suppressing remains, no position update */
            continue;
        }

        float dt = (float)(now - g->last_update) * 0.001f;
        VectorCopy(g->origin, g->prev_origin);
        VectorMA(g->origin, dt, g->velocity, g->origin);
        g->last_update = now;

        /* Check if the ghost has traveled as far as the pre-traced hit point */
        if (!g->exploded && g->has_hit &&
            cl_predict_rockets_explosion->integer) {
            float dist_sq = DistanceSquared(g->spawn_origin, g->origin);
            if (dist_sq >= g->hit_dist_sq) {
                g->exploded = true;
                g->impact_time = now;
                g->active   = false;    /* stop rendering ghost model */
                /* suppressing stays true — real entity must not appear now */
                RocketDiag_Log("PREDICTED_IMPACT", "seq=%u ent=%d pos=%.3f,%.3f,%.3f water=%d",
                               g->shot_seq, g->handoff_entnum, ROCKET_DIAG_XYZ(g->hit_pos), g->hit_water);
                CL_GhostRocketExplosion(g->hit_pos, g->hit_water);
            }
        }
    }
}

static void Ghost_AddToScene(void)
{
    if (!cl_predict_rockets->integer)
        return;
    if (!ghost_mod_rocket)
        return;

    /* Q2PRO-X weapon parts visibility — gate the predicted visuals.
     * The ghost itself is kept alive (so handoff / suppress accounting
     * stays correct); only the visual emission is skipped. */
    bool wfx_proj  = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_PROJECTILE);
    bool wfx_trail = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_TRAIL);

    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (!g->active)
            continue;

        RocketDiag_Log("GHOST_RENDER", "seq=%u ent=%d model=%d trail=%d pos=%.3f,%.3f,%.3f",
            g->shot_seq, g->handoff_entnum, wfx_proj,
            wfx_trail && !(cl_disable_particles->integer & NOPART_ROCKET_TRAIL), ROCKET_DIAG_XYZ(g->origin));
        entity_t ent;
        memset(&ent, 0, sizeof(ent));
        ent.model    = ghost_mod_rocket;
        ent.frame    = 0;
        ent.oldframe = 0;
        ent.backlerp = 0.0f;
        ent.alpha    = 1.0f;
        ent.skinnum  = 0;
        ent.flags    = RF_NOSHADOW | RF_Q2PX_PROJECTILE;
        VectorCopy(g->origin, ent.origin);
        VectorCopy(g->prev_origin, ent.oldorigin);
        vectoangles2(g->velocity, ent.angles);
        if (wfx_proj) {
            V_AddEntity(&ent);
            V_AddLight(g->origin, 200, 1.0f, 1.0f, 0.0f);
        }

        /* Part 2: emit the normal diminishing rocket trail. Build a
         * minimal centity_t shim with the two fields CL_DiminishingTrail
         * needs (lerp_origin = previous trail end, trailcount = emission
         * rate), call it, then write the updated state back to the ghost.
         * The real server rocket entity is suppressed, so this is the
         * only source of the trail while the ghost is active. */
        if (wfx_trail && !(cl_disable_particles->integer & NOPART_ROCKET_TRAIL)) {
            centity_t trail_shim;
            memset(&trail_shim, 0, sizeof(trail_shim));
            VectorCopy(g->trail_origin, trail_shim.lerp_origin);
            trail_shim.trailcount = g->trailcount;
            trail_shim.fx_residue = g->fx_residue;
            CL_Q2PX_ProjectileParticlesBegin();
            CL_DiminishingTrail(&trail_shim, g->origin, DT_ROCKET);
            CL_Q2PX_ProjectileParticlesEnd();
            g->trailcount = trail_shim.trailcount;
            g->fx_residue = trail_shim.fx_residue;
            VectorCopy(trail_shim.lerp_origin, g->trail_origin);
        }
    }
}

void Ghost_TryHandoff(centity_t *cent, const centity_state_t *state)
{
    if (cl.oldframe.valid && cent->serverframe != cl.oldframe.number)
        ghost_projectile_forget_entity(state->number);
    /* Dispatch: rocket ghost handoff (EF_ROCKET) OR hyperblaster bolt
     * handoff (local HB candidate — classifier-based, not effect-bit).
     *
     * Round 2 (architecture answer): HB dispatch no longer gates on
     * `EF_HYPERBLASTER` because vanilla player HB only sets that effect
     * bit on some fire frames, leaving most of the stream effectless
     * and invisible to the old gate. The new classifier uses projectile
     * model + local burst correlation + spatial corridor to decide.
     *
     * The rocket branch is unchanged. */
    if (Ghost_IsHBServerCandidate(state, state->origin)) {
        ghost_hb_try_handoff(state);
        /* Fall through — an entity cannot be both a rocket and a laser
         * bolt, but the branch is cheap and the early-return below
         * handles non-rocket cases without wasted work. */
    }

    if (!cl_predict_rockets->integer)
        return;
    if (!(state->effects & EF_ROCKET))
        return;

    unsigned now = cls.realtime;
    ghost_t *best = NULL;
    float best_dist = GHOST_HANDOFF_DIST;

    /* Part A2: strict spatial match only — no permissive timing-only
     * fallback. The old fallback picked ANY unmatched ghost within the
     * timing window regardless of spatial compatibility, which meant
     * a foreign player's rocket could be handed off to our local ghost,
     * producing "rocket flies from wrong player" in multiplayer.
     *
     * Now: require spawn-position proximity. If no local ghost is
     * spatially compatible, let the server entity render normally. */
    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (!g->suppressing || g->handoff_entnum)
            continue;
        if (now - g->spawn_time > GHOST_HANDOFF_TIME)
            continue;
        float d = Distance(g->spawn_origin, state->origin);
        if (d < best_dist) {
            best_dist = d;
            best = g;
        }
    }

    if (best) {
        best->handoff_entnum = state->number;
        RocketDiag_Log("HANDOFF", "seq=%u ent=%d dist=%.3f server=%.3f,%.3f,%.3f ghost=%.3f,%.3f,%.3f",
            best->shot_seq, state->number, best_dist, ROCKET_DIAG_XYZ(state->origin), ROCKET_DIAG_XYZ(best->origin));
        /* Do NOT snap ghost origin to server origin. At high ping the
         * server entity arrives when the ghost has already flown far
         * ahead. Snapping pulls the ghost backward, looking like a
         * second rocket appearing near the muzzle. The ghost muzzle
         * offset already matches the server, so its predicted path
         * is correct — let it continue flying. */
        if (cl_predict_debug && cl_predict_debug->integer >= 2) {
            Com_Printf("ROCKET.handoff: entnum=%d dist=%.1f t=%u\n",
                       state->number, best_dist, cls.realtime);
        }
    }
}

bool Ghost_ShouldSuppress(int entnum, int effects, const vec3_t origin)
{
    /* Debug 1-2: suppress disabled (both streams visible for comparison).
     * Debug 3: suppress active with verbose logging. */
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;

    /* Round 2 (architecture answer): HB suppression no longer gates on
     * EF_HYPERBLASTER here. The caller in entities.c has already widened
     * its gate to include laser-model candidates via
     * Ghost_IsHBServerCandidate(), so by the time we reach this
     * function for any non-rocket entity it is either an HB candidate
     * (ghost_hb_bolt_should_suppress returns true) or we fall through
     * to the rocket path and return false.
     *
     * ghost_hb_bolt_should_suppress() internally checks
     * cl_predict_hyperblaster / cl_predict_debug / the local-burst
     * window, so calling it unconditionally is safe and the hot path is
     * a handful of trivial checks when no HB predict is active. */
    if (ghost_hb_bolt_should_suppress(entnum, origin))
        return true;

    if (!cl_predict_rockets->integer)
        return false;
    if (!(effects & EF_ROCKET))
        return false;

    /* Part A2: multiplayer-safe rocket suppression. The old logic
     * unconditionally suppressed ANY EF_ROCKET entity while any local
     * ghost had `suppressing` set but no handoff entnum yet. That was
     * unsafe: a foreign player's rocket could be hidden by our ghost.
     *
     * New model:
     *   1. Post-handoff: exact entnum match (authoritative). Also
     *      snap the ghost to the server's origin to keep the visible
     *      ghost aligned with the real rocket.
     *   2. Pre-handoff: tight spatial fallback — suppress only if
     *      the server entity is within GHOST_HANDOFF_DIST of any
     *      unmatched local ghost's spawn origin AND we recently
     *      fired a local rocket. This catches the single-frame
     *      window between server entity arrival and TryHandoff. */
    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (!g->suppressing)
            continue;

        if (g->handoff_entnum) {
            /* Post-handoff: exact entnum match. No origin snap — at
             * high ping the server entity is far behind the ghost,
             * snapping pulls the ghost backward creating a visible
             * "second rocket" near the muzzle. */
            if (entnum == g->handoff_entnum)
                return true;
        }
    }

    /* Pre-handoff fallback: require recent local fire + spatial proximity. */
    if (last_rocket_spawn && cls.realtime - last_rocket_spawn < GHOST_HANDOFF_TIME) {
        for (int i = 0; i < MAX_GHOSTS; i++) {
            const ghost_t *g = &ghosts[i];
            if (!g->suppressing || g->handoff_entnum)
                continue;
            if (Distance(origin, g->spawn_origin) < GHOST_HANDOFF_DIST)
                return true;
        }
    }
    return false;
}

/*
 * Returns true if an incoming TE_ROCKET_EXPLOSION at `pos` should be
 * suppressed because a ghost explosion was already spawned there.
 * Only called when cl_predict_rockets AND cl_predict_rockets_explosion are on.
 */
bool GhostRocket_ShouldSuppressExplosion(const vec3_t pos)
{
    RocketDiag_Log("SERVER_IMPACT", "pos=%.3f,%.3f,%.3f rockets=%d explosions=%d debug=%d",
                   ROCKET_DIAG_XYZ(pos), cl_predict_rockets->integer,
                   cl_predict_rockets_explosion->integer, cl_predict_debug->integer);
    if (RocketDiag_Enabled()) {
        for (int i = 0; i < MAX_GHOSTS; i++) {
            const ghost_t *g = &ghosts[i];
            if (!g->shot_seq) continue;
            RocketDiag_Log("IMPACT_CANDIDATE", "slot=%d seq=%u ent=%d age=%u active=%d suppressing=%d exploded=%d hit=%d distance=%.3f hitpos=%.3f,%.3f,%.3f",
                i, g->shot_seq, g->handoff_entnum, cls.realtime-g->spawn_time,
                g->active, g->suppressing, g->exploded, g->has_hit,
                Distance(g->hit_pos, pos), ROCKET_DIAG_XYZ(g->hit_pos));
        }
    }
    if (!cl_predict_rockets->integer)
        return false;
    if (!cl_predict_rockets_explosion->integer)
        return false;
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;

    ghost_t *best = NULL;
    float best_dist = FLT_MAX;
    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (!g->shot_seq || (!g->active && !g->suppressing && !g->exploded) ||
            !ghost_projectile_impact_candidate(g->has_hit, g->server_impacted,
                g->exploded, g->impact_time, g->spawn_time, g->hit_dist_sq,
                GHOST_ROCKET_SPEED, g->hit_pos, pos, 128.0f))
            continue;
        float d = DistanceSquared(g->hit_pos, pos);
        if (d < best_dist || (d == best_dist && best && g->spawn_time < best->spawn_time)) {
            best = g;
            best_dist = d;
        }
    }
    if (!best) {
        RocketDiag_Log("IMPACT_MISS", "no pending local rocket impact");
        return false;
    }
    bool already_played = best->exploded;
    best->server_impacted = true;
    best->active = false;  /* server-first: never emit the pending ghost impact */
    if (!best->handoff_entnum || ghost_projectile_entity_gone(best->handoff_entnum)) {
        best->suppressing = false;
        best->handoff_entnum = 0;
    }
    RocketDiag_Log("IMPACT_RESOLVED", "seq=%u predicted_first=%d distance=%.3f",
                   best->shot_seq, already_played, sqrtf(best_dist));
    return already_played;
}

/* =========================================================================
 * RAILGUN GHOST
 * =========================================================================
 *
 * Fire sequence:
 *   1. Rising edge of attack + weapon = railgun → trace in aim direction
 *   2. CL_GhostRailTrail(start, end) renders beam + spiral via existing
 *      laser/particle pools (fades naturally, no per-frame update needed)
 *   3. When server TE_RAILTRAIL/TE_RAILTRAIL2 arrives, GhostRail_ShouldSuppress()
 *      matches by direction (dot >= 0.95) + timing and returns true → tent.c
 *      skips CL_RailTrail() for that packet, avoiding the duplicate
 * ========================================================================= */

#define MAX_GHOST_RAILS     4
#define GHOST_RAIL_TIMEOUT  2000        /* ms: kill ghost if no server match */
#define GHOST_RAIL_HANDOFF  1500        /* ms: only match tents within N ms */
#define GHOST_RAIL_DIR_DOT  0.90f       /* cos ~26° — relaxed for high-latency tolerance */
#define GHOST_RAIL_MAXDIST  8192.0f

#define GHOST_RAIL_MUZZLE_FORWARD   20.0f
#define GHOST_RAIL_MUZZLE_RIGHT      5.2f
#define GHOST_RAIL_MUZZLE_UP        -7.0f

typedef struct {
    bool        active;
    vec3_t      start;          /* muzzle position */
    vec3_t      end;            /* hit point (from trace) */
    vec3_t      fwd_norm;       /* normalized aim direction */
    unsigned    spawn_time;
    bool        handoff_done;
    uint32_t    shot_seq;       /* PCE-1 shot identity */
} ghost_rail_t;

static ghost_rail_t ghost_rails[MAX_GHOST_RAILS];
static qhandle_t    ghost_sfx_rail;
static qhandle_t    ghost_sfx_rail_rack;
static unsigned     last_rail_spawn;

static bool ghost_weapon_is_rg(void)
{
    return ghost_resolve_weapon(NULL) == GW_RAILGUN;
}

static ghost_rail_t *ghost_rail_alloc(void)
{
    for (int i = 0; i < MAX_GHOST_RAILS; i++) {
        if (!ghost_rails[i].active)
            return &ghost_rails[i];
    }
    ghost_rail_t *oldest = &ghost_rails[0];
    for (int i = 1; i < MAX_GHOST_RAILS; i++) {
        if (ghost_rails[i].spawn_time < oldest->spawn_time)
            oldest = &ghost_rails[i];
    }
    return oldest;
}

static void ghost_rail_spawn(const vec3_t forward, const vec3_t right, const vec3_t up)
{
    ghost_fire_admitted_();
    /* Muzzle position (hand-aware: matches view-weapon left/right/center) */
    vec3_t base, muzzle;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(muzzle, base, forward, right, up,
                         GHOST_RAIL_MUZZLE_FORWARD,
                         GHOST_RAIL_MUZZLE_RIGHT,
                         GHOST_RAIL_MUZZLE_UP);

    /* Trace to find hit point (BSP only — no player entities on client) */
    vec3_t trace_end;
    VectorMA(muzzle, GHOST_RAIL_MAXDIST, forward, trace_end);
    trace_t tr;
    CL_Trace(&tr, muzzle, trace_end, vec3_origin, vec3_origin, MASK_SHOT);

    ghost_rail_t *g = ghost_rail_alloc();
    g->active       = true;
    g->spawn_time   = cls.realtime;
    g->shot_seq     = ghost_next_shot_seq_();
    g->handoff_done = false;
    VectorCopy(muzzle, g->start);
    VectorCopy(tr.endpos, g->end);
    VectorCopy(forward, g->fwd_norm);

    last_rail_spawn = cls.realtime;
    ghost_start_gun_anim();

    /* The later TE_RAILTRAIL is not self-identifying.  Record ownership now so
     * its exact beam can damage only this client's cosmetic wildlife. */
    CL_RecordLocalImpactCtx(WSG_RAILGUN, muzzle, forward);

    /* Render immediate ghost beam (laser + particle pools handle lifetime) */
    CL_GhostRailTrail(g->start, g->end);

    /* Muzzle flash via shared helper — same timing as server path. */
    CL_AddPredictedWeaponMuzzleFX(MFLASH_RAIL,
        (const vec3_t) { GHOST_RAIL_MUZZLE_FORWARD, GHOST_RAIL_MUZZLE_RIGHT, GHOST_RAIL_MUZZLE_UP },
        12.0f);

    /* Play fire sound immediately */
    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire: railgun t=%u\n", cls.realtime);
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, ghost_sfx_rail,
                 1.0f, ATTN_NORM, 0, WSG_RAILGUN);
    /* Match the complete server muzzle sound, including its delayed rack. */
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO, ghost_sfx_rail_rack,
                 1.0f, ATTN_NORM, 0.4f, WSG_RAILGUN);

    ghost_note_ammo_usage(1);   /* railgun = 1 slug per shot */
}

bool GhostRail_ShouldSuppress(void)
{
    if (!cl_predict_railgun->integer)
        return false;
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;

    /* te.pos1 = beam start, te.pos2 = beam end — set by CL_ParseTEntPacket */
    vec3_t ent_dir;
    VectorSubtract(te.pos2, te.pos1, ent_dir);
    float len = VectorNormalize(ent_dir);
    if (len < 1.0f)
        return false;

    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_RAILS; i++) {
        ghost_rail_t *g = &ghost_rails[i];
        if (!g->active || g->handoff_done)
            continue;
        if (now - g->spawn_time > GHOST_RAIL_HANDOFF)
            continue;
        if (DotProduct(g->fwd_norm, ent_dir) >= GHOST_RAIL_DIR_DOT) {
            g->handoff_done = true;
            return true;
        }
    }
    return false;
}

/* Expire timed-out rail ghosts (no per-frame position update needed — beams
 * live in the laser/particle pools and fade on their own). */
static void ghost_rail_update(void)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_RAILS; i++) {
        ghost_rail_t *g = &ghost_rails[i];
        if (g->active && now - g->spawn_time > GHOST_RAIL_TIMEOUT)
            g->active = false;
    }
}

/* =========================================================================
 * SHOTGUN / SUPER SHOTGUN GHOST
 * =========================================================================
 *
 * Fire sequence:
 *   1. Rising edge + weapon = SG/SSG → cast N pellet traces with server-matching
 *      spread parameters (random seeds differ from server, so impact positions
 *      won't be identical, but the visual density/coverage is the same)
 *   2. CL_GhostShotgunHit() called for each BSP hit: particles + smoke, or
 *      water splash if the hit point is in water/slime/lava
 *   3. Muzzle flash + fire sound immediately
 *   4. GhostShotgun_ShouldSuppress(): suppress incoming TE_SHOTGUN tents that
 *      arrive within the timing window AND originate in our fire direction
 *      (dot(te.pos1 - muzzle, our_forward) > threshold).
 *      This distinguishes our pellets from other players' shots.
 *   5. cl_predict_debug 1: suppression disabled, both effects visible
 *
 * SSG specifics:
 *   Server fires two burst of 10 pellets: one with aim_yaw−5° and one with
 *   aim_yaw+5°.  We replicate this exactly.
 * ========================================================================= */

#define MAX_GHOST_SHOTGUNS  4
#define SG_PELLETS          12
#define SSG_PELLETS         20          /* 2 × 10 */
#define SG_HSPREAD          500.0f
#define SG_VSPREAD          500.0f
#define SSG_HSPREAD         1000.0f
#define SSG_VSPREAD         500.0f
#define SSG_YAW_OFFSET      5.0f       /* degrees, ±, matching server p_weapon.c */
#define GHOST_SG_TRACE_LEN  8192.0f
#define GHOST_SG_HANDOFF    800         /* ms: suppress window */
#define GHOST_SG_TIMEOUT    1200        /* ms: total lifetime */
#define GHOST_SG_DIR_DOT    0.50f       /* cos ~60°: wide enough for max spread */

/* Muzzle offsets from effects.c MZ_SHOTGUN / MZ_SSHOTGUN */
#define SG_MUZZLE_FORWARD   26.5f
#define SG_MUZZLE_RIGHT      8.6f
#define SG_MUZZLE_UP        -9.5f
#define SSG_MUZZLE_FORWARD  25.0f
#define SSG_MUZZLE_RIGHT     7.0f
#define SSG_MUZZLE_UP       -5.5f

typedef struct {
    bool        active;
    bool        is_ssg;
    bool        suppress_done;  /* suppress window expired */
    vec3_t      muzzle;         /* fire origin for direction matching */
    vec3_t      forward;        /* normalized aim direction */
    unsigned    spawn_time;
    uint32_t    shot_seq;       /* PCE-1 shot identity */
} ghost_shotgun_t;

static ghost_shotgun_t  ghost_shotguns[MAX_GHOST_SHOTGUNS];
static qhandle_t        ghost_sfx_sg_fire;      /* weapons/shotgf1b.wav */
static qhandle_t        ghost_sfx_sg_rack;      /* weapons/shotgr1b.wav */
static qhandle_t        ghost_sfx_ssg_fire;     /* weapons/sshotf1b.wav */
static cvar_t          *cl_predict_shotgun;
static cvar_t          *cl_predict_super_shotgun;
static unsigned         last_sg_spawn;

static bool ghost_weapon_is_ssg(void)
{
    return ghost_resolve_weapon(NULL) == GW_SUPER_SHOTGUN;
}

static bool ghost_weapon_is_sg(void)
{
    return ghost_resolve_weapon(NULL) == GW_SHOTGUN;
}

static ghost_shotgun_t *ghost_shotgun_alloc(void)
{
    for (int i = 0; i < MAX_GHOST_SHOTGUNS; i++)
        if (!ghost_shotguns[i].active)
            return &ghost_shotguns[i];
    /* reclaim oldest */
    ghost_shotgun_t *oldest = &ghost_shotguns[0];
    for (int i = 1; i < MAX_GHOST_SHOTGUNS; i++)
        if (ghost_shotguns[i].spawn_time < oldest->spawn_time)
            oldest = &ghost_shotguns[i];
    return oldest;
}

/* Cast one pellet trace from muzzle in direction (forward + right*r + up*u).
 * r and u are already scaled spread offsets (crandom() * spread). */
static void ghost_contact_admit_(weapon_sound_group_t wsg, uint32_t shot_seq,
                                 uint16_t subimpact, const vec3_t pos,
                                 const vec3_t normal, const vec3_t start,
                                 bool flesh, int entnum);

static void ghost_shotgun_pellet(const vec3_t muzzle,
                                 const vec3_t fwd, const vec3_t rt, const vec3_t up,
                                 float r, float u, weapon_sound_group_t wsg,
                                 uint32_t shot_seq, uint16_t subimpact)
{
    vec3_t end;
    VectorMA(muzzle, GHOST_SG_TRACE_LEN, fwd, end);
    VectorMA(end, r, rt, end);
    VectorMA(end, u, up, end);

    {
        vec3_t dir;
        VectorSubtract(end, muzzle, dir);
        if (VectorNormalize(dir) > 0.05f)
            CL_AVFX_WeaponWaterImpactFireTrace(wsg, muzzle, dir);
    }

    trace_t tr;
    /* Include CONTENTS_PLAYER so the trace hits other players in extended
     * protocol (without it CL_ClipMoveToEntities skips player entities). */
    CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SHOT | CONTENTS_PLAYER);
    if (tr.fraction >= 1.0f)
        return;     /* missed — no effect */

    /* This is the exact predicted local pellet path.  Sending it here is both
     * earlier and more reliable than waiting for TE_SHOTGUN: that network
     * effect is intentionally suppressed when the predicted Shotgun owns the
     * visuals, and previously left cosmetic wildlife completely untouched. */
    CL_AVFX_WildlifeWeaponPath(wsg, muzzle, tr.endpos, tr.plane.normal);

    /* Check if hit a player entity — show blood, not a wall puff. */
    const centity_t *hit_ent = (const centity_t *)tr.ent;
    int entnum = (int)(hit_ent - cl_entities);
    if (entnum >= 1 && entnum <= cl.maxclients) {
        /* The PREDICTED local flesh contact.  This is the one place that knows
         * this pellet hit a player, so it is where the typed predicted-contact
         * record is admitted (TZ 5.5.1). */
        ghost_contact_admit_(wsg, shot_seq, subimpact, tr.endpos,
                             tr.plane.normal, muzzle, true, entnum);
        if (WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_IMPACT_FLESH))
            CL_ParticleEffect(PFAM_BLOOD_RED, tr.endpos,
                              tr.plane.normal, 0xe8, 60);
        return;
    }

    ghost_contact_admit_(wsg, shot_seq, subimpact, tr.endpos,
                         tr.plane.normal, muzzle, false, 0);

    /* Hit BSP / brush model — normal wall impact effect. */
    int contents = CM_PointContents(tr.endpos, cl.bsp->nodes, cl.csr.extended);
    bool in_fluid = !!(contents & (CONTENTS_WATER | CONTENTS_SLIME | CONTENTS_LAVA));
    CL_GhostShotgunHit(tr.endpos, tr.plane.normal, in_fluid);
}

/* Cast all pellets for the given weapon type */
static void ghost_shotgun_cast_pellets(const vec3_t muzzle,
                                       const vec3_t fwd, const vec3_t rt, const vec3_t up,
                                       bool is_ssg, uint32_t shot_seq)
{
    if (is_ssg) {
        /* Two bursts of 10 at ±5° yaw — mirrors server p_weapon.c exactly:
         *   v[YAW] = v_angle[YAW] ± 5; AngleVectors(v, forward, right, NULL);
         * Use cl.predicted_angles directly (no round-trip through vectoangles2). */
        for (int burst = 0; burst < 2; burst++) {
            vec3_t bfwd, brt, bup;
            vec3_t bang;
            VectorCopy(cl.predicted_angles, bang);
            bang[YAW] += (burst == 0) ? -SSG_YAW_OFFSET : SSG_YAW_OFFSET;
            AngleVectors(bang, bfwd, brt, bup);

            for (int p = 0; p < SSG_PELLETS / 2; p++) {
                float r = crand() * SSG_HSPREAD;
                float u = crand() * SSG_VSPREAD;
                ghost_shotgun_pellet(muzzle, bfwd, brt, bup, r, u,
                                     WSG_SUPERSHOTGUN, shot_seq,
                                     (uint16_t)(burst * (SSG_PELLETS / 2) + p));
            }
        }
    } else {
        for (int p = 0; p < SG_PELLETS; p++) {
            float r = crand() * SG_HSPREAD;
            float u = crand() * SG_VSPREAD;
            ghost_shotgun_pellet(muzzle, fwd, rt, up, r, u, WSG_SHOTGUN,
                                 shot_seq, (uint16_t)p);
        }
    }
}

static void ghost_shotgun_spawn(bool is_ssg,
                                const vec3_t forward, const vec3_t right, const vec3_t up)
{
    ghost_fire_admitted_();
    float mf = is_ssg ? SSG_MUZZLE_FORWARD : SG_MUZZLE_FORWARD;
    float mr = is_ssg ? SSG_MUZZLE_RIGHT   : SG_MUZZLE_RIGHT;
    float mu = is_ssg ? SSG_MUZZLE_UP      : SG_MUZZLE_UP;

    vec3_t base, muzzle;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(muzzle, base, forward, right, up, mf, mr, mu);

    ghost_shotgun_t *g = ghost_shotgun_alloc();
    g->active        = true;
    g->is_ssg        = is_ssg;
    g->suppress_done = false;
    g->spawn_time    = cls.realtime;
    g->shot_seq      = ghost_next_shot_seq_();
    VectorCopy(muzzle,  g->muzzle);
    VectorCopy(forward, g->forward);

    last_sg_spawn = cls.realtime;
    ghost_start_gun_anim();

    if (cl_predict_debug->integer) {
        int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
        Com_Printf("ghost_sg: is_ssg=%d model=[%s] hspread=%.0f pellets=%d\n",
                   (int)is_ssg,
                   gun_ci ? cl.configstrings[cl.csr.models + gun_ci] : "(none)",
                   is_ssg ? SSG_HSPREAD : SG_HSPREAD,
                   is_ssg ? SSG_PELLETS : SG_PELLETS);
    }

    /* Cast all pellet traces and spawn predicted hit effects */
    if (cl.bsp)
        ghost_shotgun_cast_pellets(muzzle, forward, right, up, is_ssg,
                                   g->shot_seq);

    /* Muzzle flash via shared helper — same timing as server path. */
    CL_AddPredictedWeaponMuzzleFX(is_ssg ? MFLASH_SHOTG2 : MFLASH_SHOTG,
        (const vec3_t) { mf, mr, mu }, 12.0f);

    /* Fire sounds */
    if (is_ssg) {
        S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON,
                     ghost_sfx_ssg_fire, 1.0f, ATTN_NORM, 0, WSG_SUPERSHOTGUN);
    } else {
        S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON,
                     ghost_sfx_sg_fire, 1.0f, ATTN_NORM, 0, WSG_SHOTGUN);
        S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                     ghost_sfx_sg_rack, 1.0f, ATTN_NORM, 0.1f, WSG_SHOTGUN);
    }

    ghost_note_ammo_usage(is_ssg ? 2 : 1);  /* SSG = 2 shells, SG = 1 shell */
}

/* Q2PRO-X 1.6 PCE-1 — the accepted shotgun matcher, now TYPED.  The logic is
 * unchanged; it additionally reports WHICH local shot matched, so the Player
 * Contact layer can reconcile against the same decision instead of running a
 * second distance/time matcher (TZ 5.5.1).  The boolean entry point below is a
 * thin compatibility wrapper. */
static bool ghost_shotgun_reconcile_(const vec3_t impact, uint32_t *out_seq,
                                     weapon_sound_group_t *out_wsg)
{
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;

    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_SHOTGUNS; i++) {
        ghost_shotgun_t *g = &ghost_shotguns[i];
        if (!g->active || g->suppress_done)
            continue;
        /* Check relevant cvar */
        if (g->is_ssg && !cl_predict_super_shotgun->integer)
            continue;
        if (!g->is_ssg && !cl_predict_shotgun->integer)
            continue;
        if (now - g->spawn_time > GHOST_SG_HANDOFF)
            continue;

        /* Impact must be roughly in the direction we fired.
         * This distinguishes our pellets from other players' shots. */
        vec3_t to_impact;
        VectorSubtract(impact, g->muzzle, to_impact);
        if (VectorNormalize(to_impact) < 1.0f
            || DotProduct(g->forward, to_impact) > GHOST_SG_DIR_DOT) {
            if (out_seq) *out_seq = g->shot_seq;
            if (out_wsg) *out_wsg = g->is_ssg ? WSG_SUPERSHOTGUN : WSG_SHOTGUN;
            return true;
        }
    }
    return false;
}

bool GhostShotgun_ShouldSuppress(void)
{
    /* te.pos1 = impact point, already set by CL_ParseTEntPacket */
    return ghost_shotgun_reconcile_(te.pos1, NULL, NULL);
}

static void ghost_shotgun_update(void)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_SHOTGUNS; i++) {
        ghost_shotgun_t *g = &ghost_shotguns[i];
        if (!g->active)
            continue;
        if (now - g->spawn_time > GHOST_SG_TIMEOUT)
            g->active = false;
        else if (now - g->spawn_time > GHOST_SG_HANDOFF)
            g->suppress_done = true;
    }
}

/* =========================================================================
 * CHAINGUN GHOST
 *
 * The chaingun fires continuously while the attack button is held, at one
 * server frame (100 ms) per bullet — up to 3 bullets per frame at full spin.
 *
 * Ghost design:
 *   - While attacking, fire a predicted bullet trace every GHOST_CG_INTERVAL ms
 *     (100 ms) — matching the server's 10 Hz tick.
 *   - Shots 1–5: 1 bullet per interval (spin-up). Shots 6+: scale to 3 bullets
 *     per interval (full-spin). This mirrors Chaingun_Fire gun_frame behaviour:
 *       gun_frame 5–9  → 1 bullet
 *       gun_frame 10–14 → 1–2 bullets (we use 2 after shot 5)
 *       gun_frame 15+  → 3 bullets
 *   - Each bullet trace: random spread DEFAULT_BULLET_HSPREAD / DEFAULT_BULLET_VSPREAD
 *     (300/500) in client coordinate system.
 *   - Hit effects: CL_GhostBulletHit() — particles 0/40 + smoke + ricochet sound
 *     (identical to TE_GUNSHOT). Player bbox hits: blood particles (TE_BLOOD).
 *   - Muzzle flash: MZ_CHAINGUN1 (1 shot) / MZ_CHAINGUN2 (2) / MZ_CHAINGUN3 (3).
 *   - Fire sound: random weapons/machgf1b..machgf5b.wav on CHAN_WEAPON.
 *   - Weapon loop sound: weapons/chngnl1a.wav on CHAN_AUTO (set as weapon_sound).
 *   - GhostChaingun_ShouldSuppressGunshot(): suppress incoming TE_GUNSHOT that
 *     originates in our fire direction within the timing window.
 *   - Ghost_ShouldSuppressMuzzleFlash handles MZ_CHAINGUN1/2/3 suppression.
 *   - cl_predict_debug 1: suppression disabled.
 * ========================================================================= */

#define CG_HSPREAD      300.0f  /* DEFAULT_BULLET_HSPREAD */
#define CG_VSPREAD      500.0f  /* DEFAULT_BULLET_VSPREAD */
#define CG_TRACE_LEN    8192.0f
#define GHOST_CG_TIMEOUT    1500    /* ms: suppress window per burst */
#define GHOST_CG_DIR_DOT    0.5f   /* cos ~60° — generous, bullets spread more than pellets */

/* Muzzle offsets for v_chain/tris.md2 (from effects.c MZ_CHAINGUN*) */
#define CG_MUZZLE_FORWARD   29.0f
#define CG_MUZZLE_RIGHT      9.7f
#define CG_MUZZLE_UP       -10.0f

#define MAX_GHOST_CG        8   /* simultaneous burst records */

typedef struct {
    bool        active;
    bool        suppress_done;
    vec3_t      muzzle;
    vec3_t      forward;
    unsigned    spawn_time;
    int         shots;          /* 1, 2, or 3 — for debug output */
    uint32_t    shot_seq;       /* PCE-1 shot identity */
} ghost_cg_t;

static ghost_cg_t   ghost_cgs[MAX_GHOST_CG];
static cvar_t      *cl_predict_chaingun;
static unsigned     last_cg_spawn;
static int          cg_shot_count;      /* how many CG ticks fired this press */
static bool         cg_was_firing;      /* true if we played spin-up, so we know to play spin-down */
static int          cg_mz_suppress_count; /* how many server MZ_CHAINGUN events to suppress */

/* Ricochet sounds (same as TE_GUNSHOT path) */
static qhandle_t ghost_sfx_ric1;
static qhandle_t ghost_sfx_ric2;
static qhandle_t ghost_sfx_ric3;

/* Spin-up / spin-down sounds */
static qhandle_t ghost_sfx_cg_spinup;   /* weapons/chngnu1a.wav */
static qhandle_t ghost_sfx_cg_spindown; /* weapons/chngnd1a.wav */

/* Configstring indices for suppressing server svc_sound spin events */
static int ghost_cg_spinup_cs_idx;
static int ghost_cg_spindown_cs_idx;

/* Suppression timestamps — one shot each per firing sequence */
static unsigned ghost_cg_spinup_supp_time;
static unsigned ghost_cg_spindown_supp_time;

static bool ghost_weapon_is_cg(void)
{
    return ghost_resolve_weapon(NULL) == GW_CHAINGUN;
}

static ghost_cg_t *ghost_cg_alloc(void)
{
    for (int i = 0; i < MAX_GHOST_CG; i++)
        if (!ghost_cgs[i].active)
            return &ghost_cgs[i];
    /* reclaim oldest */
    ghost_cg_t *oldest = &ghost_cgs[0];
    for (int i = 1; i < MAX_GHOST_CG; i++)
        if (ghost_cgs[i].spawn_time < oldest->spawn_time)
            oldest = &ghost_cgs[i];
    return oldest;
}

/* Spawn particles + smoke + optional ricochet for a bullet wall hit */
static void ghost_bullet_hit_wall(const vec3_t pos, const vec3_t normal,
                                  weapon_sound_group_t wsg)
{
    /* Q2PRO-X weapon parts visibility — visual-only gate; the ricochet
     * sound below continues to fire independently of this visual gate. */
    if (WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_IMPACT_WALL)) {
        /* TE_GUNSHOT: CL_ParticleEffect(pos, dir, 0, 40) + CL_BulletImpactFlash */
        CL_ParticleEffect(PFAM_GUN_PUFF, pos, normal, 0, 40);
        CL_BulletImpactFlash(pos);
    }

    /* Ricochet sound — 1 in 8 chance (mirrors server probability) */
    int r = Q_rand() & 7;
    if (r == 1 && ghost_sfx_ric1)
        S_StartTaggedSound(pos, 0, 0, ghost_sfx_ric1, 1, ATTN_NORM, 0, wsg);
    else if (r == 2 && ghost_sfx_ric2)
        S_StartTaggedSound(pos, 0, 0, ghost_sfx_ric2, 1, ATTN_NORM, 0, wsg);
    else if (r == 3 && ghost_sfx_ric3)
        S_StartTaggedSound(pos, 0, 0, ghost_sfx_ric3, 1, ATTN_NORM, 0, wsg);
}

/* Trace a single bullet from muzzle in (forward + right*r + up*u) direction */
static void ghost_cg_bullet(const vec3_t muzzle,
                             const vec3_t fwd, const vec3_t rt, const vec3_t up,
                             float r, float u, weapon_sound_group_t wsg,
                             uint32_t shot_seq, uint16_t subimpact)
{
    vec3_t end;
    VectorMA(muzzle, CG_TRACE_LEN, fwd, end);
    VectorMA(end,    r,            rt,  end);
    VectorMA(end,    u,            up,  end);

    {
        vec3_t dir;
        VectorSubtract(end, muzzle, dir);
        if (VectorNormalize(dir) > 0.05f)
            CL_AVFX_WeaponWaterImpactFireTrace(wsg, muzzle, dir);
    }

    trace_t tr;
    CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SHOT | CONTENTS_PLAYER);

    if (tr.fraction >= 1.0f)
        return;

    /* Player bbox hit → blood */
    const centity_t *hit_ent = (const centity_t *)tr.ent;
    int entnum = (int)(hit_ent - cl_entities);
    if (entnum >= 1 && entnum <= cl.maxclients) {
        ghost_contact_admit_(wsg, shot_seq, subimpact, tr.endpos,
                             tr.plane.normal, muzzle, true, entnum);
        if (WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_IMPACT_FLESH)
            && !(cl_disable_particles->integer & NOPART_BLOOD))
            CL_ParticleEffect(PFAM_BLOOD_RED, tr.endpos,
                              tr.plane.normal, 0xe8, 60);
        return;
    }

    /* BSP/solid hit → wall impact */
    if (tr.surface && (tr.surface->flags & SURF_SKY))
        return;

    ghost_contact_admit_(wsg, shot_seq, subimpact, tr.endpos,
                         tr.plane.normal, muzzle, false, 0);

    ghost_bullet_hit_wall(tr.endpos, tr.plane.normal, wsg);
}

/* Determine shot count based on spin-up stage */
static int ghost_cg_shot_count_for_tick(void)
{
    if (cg_shot_count <= 5)  return 1;
    if (cg_shot_count <= 10) return 2;
    return 3;
}

/* Pre-flight variant: cost for the NEXT tick if it were to spawn.
 * `ghost_cg_spawn()` increments `cg_shot_count` BEFORE looking up the
 * cost, so the preflight must evaluate the same ladder at (count + 1)
 * to match exactly what `ghost_note_ammo_usage(shots)` will record.
 * Used by the ammo admission gate in Ghost_OnFireCmd so chaingun
 * refuses to spawn a tick whose bullet count exceeds effective ammo. */
static int ghost_cg_next_tick_cost(void)
{
    int next = cg_shot_count + 1;
    if (next <= 5)  return 1;
    if (next <= 10) return 2;
    return 3;
}

static void ghost_cg_spawn(const vec3_t forward, const vec3_t right, const vec3_t up)
{
    ghost_fire_admitted_();
    cg_shot_count++;
    int shots = ghost_cg_shot_count_for_tick();

    /* Muzzle position (hand-aware: matches view-weapon left/right/center) */
    vec3_t base, muzzle;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(muzzle, base, forward, right, up,
                         CG_MUZZLE_FORWARD, CG_MUZZLE_RIGHT, CG_MUZZLE_UP);

    /* Store burst record for suppression */
    ghost_cg_t *g = ghost_cg_alloc();
    g->active       = true;
    g->suppress_done = false;
    g->spawn_time   = cls.realtime;
    g->shot_seq     = ghost_next_shot_seq_();
    g->shots        = shots;
    VectorCopy(muzzle,  g->muzzle);
    VectorCopy(forward, g->forward);

    last_cg_spawn = cls.realtime;
    cg_mz_suppress_count++;         /* one server MZ_CHAINGUN per ghost tick */
    ghost_start_gun_anim();

    // Record impact context for TE_GUNSHOT disambiguation.
    CL_RecordLocalImpactCtx(WSG_CHAINGUN, muzzle, forward);

    /* Spin-up sound — play once on the very first tick of each firing sequence */
    if (cg_shot_count == 1) {
        if (ghost_sfx_cg_spinup)
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                         ghost_sfx_cg_spinup, 1.0f, ATTN_NORM, 0, WSG_CHAINGUN);
        ghost_cg_spinup_supp_time = cls.realtime;
        cg_was_firing = true;
    }

    if (cl_predict_debug->integer) {
        int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
        Com_Printf("ghost_cg: shots=%d tick=%d model=[%s]\n",
                   shots, cg_shot_count,
                   gun_ci ? cl.configstrings[cl.csr.models + gun_ci] : "(none)");
    }

    /* Trace all bullets for this tick */
    if (cl.bsp) {
        for (int i = 0; i < shots; i++) {
            /* Server uses: r = 7 + crandom()*4, u = crandom()*4 — offset from right
             * We replicate using same spread constants converted to spread units.
             * crandom() ∈ [-1,1]; scale to match DEFAULT_BULLET spread via forward×8192. */
            float r = crand() * (CG_HSPREAD / 8192.0f) * CG_TRACE_LEN;
            float u = crand() * (CG_VSPREAD / 8192.0f) * CG_TRACE_LEN;
            ghost_cg_bullet(muzzle, forward, right, up, r, u, WSG_CHAINGUN,
                            g->shot_seq, (uint16_t)i);
        }
    }

    /* Muzzle flash — pick by shot count; shared helper path. */
    CL_AddPredictedWeaponMuzzleFX(MFLASH_MACHN,
        (const vec3_t) { CG_MUZZLE_FORWARD, CG_MUZZLE_RIGHT, CG_MUZZLE_UP },
        12.0f + (shots - 1) * 4.0f);

    /* Fire sound — random machgf1b..machgf5b for each bullet (matches server) */
    for (int i = 0; i < shots; i++) {
        char sndname[32];
        Q_snprintf(sndname, sizeof(sndname), "weapons/machgf%ib.wav", (Q_rand() % 5) + 1);
        qhandle_t sfx = S_RegisterSound(sndname);
        float delay = i * 0.033f;  /* stagger like MZ_CHAINGUN2/3 in effects.c */
        if (sfx)
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, sfx, 1.0f, ATTN_NORM, delay, WSG_CHAINGUN);
    }

    ghost_note_ammo_usage(shots); /* chaingun = 1 bullet per tick, scaled by burst level */
}

/* The accepted chaingun matcher, typed (see the shotgun note above). */
static bool ghost_cg_reconcile_(const vec3_t impact, uint32_t *out_seq)
{
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;
    if (!cl_predict_chaingun || !cl_predict_chaingun->integer)
        return false;

    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_CG; i++) {
        ghost_cg_t *g = &ghost_cgs[i];
        if (!g->active || g->suppress_done)
            continue;
        if (now - g->spawn_time > GHOST_CG_TIMEOUT)
            continue;

        /* Direction check: the impact must be roughly in our fire direction */
        vec3_t to_impact;
        VectorSubtract(impact, g->muzzle, to_impact);
        if (VectorNormalize(to_impact) < 1.0f
            || DotProduct(g->forward, to_impact) > GHOST_CG_DIR_DOT) {
            if (out_seq) *out_seq = g->shot_seq;
            return true;
        }
    }
    return false;
}

bool GhostChaingun_ShouldSuppressGunshot(void)
{
    return ghost_cg_reconcile_(te.pos1, NULL);
}

static void ghost_cg_update(void)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_CG; i++) {
        ghost_cg_t *g = &ghost_cgs[i];
        if (!g->active) continue;
        if (now - g->spawn_time > GHOST_CG_TIMEOUT)
            g->active = false;
        else if (now - g->spawn_time > GHOST_CG_TIMEOUT / 2)
            g->suppress_done = true;
    }
}

/*
 * Returns true if the svc_sound for chaingun spin-up or spin-down should be
 * suppressed because the ghost already played it.  Call from parse.c svc_sound
 * handler for the local player entity on CHAN_AUTO.
 */
bool GhostChaingun_SuppressSpinSound(int entity, int channel, int sound_index)
{
    if (!cl_predict_chaingun || !cl_predict_chaingun->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;
    if (entity != cl.frame.clientNum + 1)
        return false;
    if (channel != CHAN_AUTO)
        return false;

    if (ghost_cg_spinup_cs_idx >= 0 && sound_index == ghost_cg_spinup_cs_idx) {
        if (ghost_cg_spinup_supp_time &&
            cls.realtime - ghost_cg_spinup_supp_time <= 1200) {
            ghost_cg_spinup_supp_time = 0;  /* one-shot */
            return true;
        }
    }
    if (ghost_cg_spindown_cs_idx >= 0 && sound_index == ghost_cg_spindown_cs_idx) {
        if (ghost_cg_spindown_supp_time &&
            cls.realtime - ghost_cg_spindown_supp_time <= 1200) {
            ghost_cg_spindown_supp_time = 0;
            return true;
        }
    }
    return false;
}

/*
 * Count-based MZ suppression for chaingun.
 * The time-window approach (Ghost_ShouldSuppressMuzzleFlash) eats all server
 * MZ events for 1200ms — grossly over-suppressing short bursts where the
 * server fires many more ticks than the ghost predicted.
 * Instead: suppress exactly as many server MZ events as ghost ticks fired.
 * Remaining server MZ events (due to command buffering / latency) play normally.
 */
bool GhostChaingun_ShouldSuppressMZ(int entnum)
{
    if (!cl_predict_chaingun || !cl_predict_chaingun->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;
    if (entnum != cl.frame.clientNum + 1)
        return false;
    if (cg_mz_suppress_count <= 0)
        return false;
    cg_mz_suppress_count--;
    return true;
}

/* =========================================================================
 * BLASTER GHOST
 *
 * Prediction sequence:
 *   Rising edge + weapon = blaster → play fire sound + muzzle flash immediately.
 *   Ghost_ShouldSuppressMuzzleFlash handles server MZ_BLASTER suppression via
 *   the 1200ms time-window (ghost_last_fire_time set by ghost_start_gun_anim).
 *   No flying bolt ghost — the bolt entity is server-authoritative.
 * ========================================================================= */

#define GHOST_BLASTER_INTERVAL  500     /* ms: ~5 Weapon_Generic frames at 10Hz */
#define BLASTER_MUZZLE_FORWARD  27.0f
#define BLASTER_MUZZLE_RIGHT     7.4f
#define BLASTER_MUZZLE_UP       -6.6f

static cvar_t    *cl_predict_blaster;
static qhandle_t  ghost_sfx_blaster;
static unsigned   last_blaster_spawn;

static bool ghost_weapon_is_blaster(void)
{
    return ghost_resolve_weapon(NULL) == GW_BLASTER;
}

static void ghost_blaster_spawn(void)
{
    ghost_fire_admitted_();
    last_blaster_spawn = cls.realtime;
    ghost_start_gun_anim();

    CL_AddPredictedWeaponMuzzleFX(MFLASH_BLAST,
        (const vec3_t) { BLASTER_MUZZLE_FORWARD, BLASTER_MUZZLE_RIGHT, BLASTER_MUZZLE_UP },
        8.0f);

    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire: blaster t=%u\n", cls.realtime);
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, ghost_sfx_blaster,
                 1.0f, ATTN_NORM, 0, WSG_BLASTER);

    // Record impact context for TE_BLASTER disambiguation.
    {
        vec3_t fire_start, fwd;
        VectorCopy(cl.predicted_origin, fire_start);
        fire_start[2] += cl.frame.ps.viewoffset[2];
        AngleVectors(cl.predicted_angles, fwd, NULL, NULL);
        CL_RecordLocalImpactCtx(WSG_BLASTER, fire_start, fwd);
        CL_AVFX_WeaponWaterImpactFireTrace(WSG_BLASTER, fire_start, fwd);
    }
}

/* =========================================================================
 * GRENADE LAUNCHER GHOST
 *
 * Prediction sequence:
 *   Rising edge + weapon = GL → play fire sound + loop sound + muzzle flash.
 *   Ghost_ShouldSuppressMuzzleFlash handles server MZ_GRENADE suppression.
 *   No explosion prediction — grenade trajectory involves gravity + bounces and
 *   the explosion position is unknowable at fire time.
 * ========================================================================= */

#define GHOST_GRENADE_INTERVAL  1200    /* ms: 12 Weapon_Generic frames at 10Hz (server-measured) */
#define GRENADE_MUZZLE_FORWARD  18.0f
#define GRENADE_MUZZLE_RIGHT     6.0f
#define GRENADE_MUZZLE_UP       -6.5f

static cvar_t    *cl_predict_grenades;
static qhandle_t  ghost_sfx_grenade_fire;   /* weapons/grenlf1a.wav */
static qhandle_t  ghost_sfx_grenade_rack;   /* weapons/grenlr1b.wav */
static unsigned   last_grenade_spawn;

static bool ghost_weapon_is_grenade(void)
{
    return ghost_resolve_weapon(NULL) == GW_GRENADE_LAUNCHER;
}

static void ghost_grenade_spawn(void)
{
    ghost_fire_admitted_();
    last_grenade_spawn = cls.realtime;
    ghost_start_gun_anim();

    CL_AddPredictedWeaponMuzzleFX(MFLASH_LAUNCH,
        (const vec3_t) { GRENADE_MUZZLE_FORWARD, GRENADE_MUZZLE_RIGHT, GRENADE_MUZZLE_UP },
        9.0f);

    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire: grenade t=%u\n", cls.realtime);

    ghost_note_ammo_usage(1);   /* grenade launcher = 1 grenade per shot */
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, ghost_sfx_grenade_fire,
                 1.0f, ATTN_NORM, 0, WSG_GRENADELAUNCHER);
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO, ghost_sfx_grenade_rack,
                 1.0f, ATTN_NORM, 0.1f, WSG_GRENADELAUNCHER);
}

/* =========================================================================
 * HAND GRENADE GHOST (sound prediction only)
 *
 * The hand grenade emits no MZ event.  The ghost predicts ONLY the pin cue
 * (hgrena1b.wav, the countdown) on the rising edge of attack, on CHAN_WEAPON
 * - the server's own channel - so the authoritative throw chops it at the
 * true throw moment.  The throw (hgrent1a.wav) is NEVER predicted: the
 * server samples the live button at ITS gunframe 11, so only it knows
 * whether a release throws or a re-press keeps holding.  The server's pin
 * copy is suppressed via CS-index matching in parse.c while the cycle owns
 * exactly one; the server's throw always plays and closes the transaction.
 * ========================================================================= */

static cvar_t    *cl_predict_hand_grenades;
static qhandle_t  ghost_sfx_hg_pin;       /* weapons/hgrena1b.wav */
static qhandle_t  ghost_sfx_hg_throw;     /* weapons/hgrent1a.wav */
static int        ghost_hg_pin_cs_idx;
static int        ghost_hg_throw_cs_idx;

/* Hand-grenade transaction owner.
 *
 * Raw +attack edges are only CANDIDATES: admission and completion belong to
 * this single cycle object (research 2026-08-04 §2.7).  One admitted cycle
 * produces at most ONE predicted pin; button bounce or mash inside an active
 * cycle never creates a new grenade transaction and never re-stamps
 * ownership.  The predicted pin owns EXACTLY ONE authoritative server pin
 * (pin_pending, consumed once, bounded deadline anchored at the local cue).
 * The transaction closes when the authoritative throw cue is observed, or at
 * the bounded guard. */
#define GHOST_HG_PIN_ACK_MS    2500  /* server pin @ gunframe 5 + RTT/jitter */
#define GHOST_HG_TXN_GUARD_MS  6000  /* raise + full fuse + recovery + RTT   */

/* THE THROW IS NEVER PREDICTED.  The server decides at ITS gunframe 11
 * whether a release throws or a re-pressed button keeps holding the grenade
 * (baseq2/OpenTDM sample the live button there, mash = one continuous hold).
 * The client cannot know that outcome at the release edge: the predicted
 * hgrent1a was simply wrong under mash, and it chopped the pin countdown on
 * the shared channel while the pin ownership swallowed the authoritative
 * countdown - the PO heard silence instead of 3-2-1 (2026-08-06).  The
 * authoritative throw cue always PLAYS and closes the transaction. */
typedef struct {
    bool     active;         /* cycle admitted, not yet retired */
    bool     released;       /* the release edge consumed by this cycle */
    int      serial;         /* monotonic transaction id */
    unsigned admit_time;     /* rising-edge admission */
    unsigned release_time;
    bool     pin_played;     /* predicted pin actually started locally */
    bool     pin_pending;    /* one authoritative pin still owed suppression */
    unsigned pin_deadline;
    unsigned guard_deadline; /* bounded life of the whole transaction */
    bool     server_fired;   /* the snapshot showed the FIRING sequence */
} ghost_hg_cycle_t;

static ghost_hg_cycle_t hg_cycle;
static int              hg_cycle_serial;

/* The grenade view-weapon frame map (identical in baseq2 and OpenTDM):
 * gunframe 1..15 is the FIRING sequence (pin at 5, hold at 11, throw at
 * 12..15), 16..48 is idle, 0 is the pre-activate state. */
#define GHOST_HG_FIRE_FIRST  1
#define GHOST_HG_FIRE_LAST   15

static bool ghost_hg_server_firing_(void)
{
    int gf = cl.frame.ps.gunframe;
    return gf >= GHOST_HG_FIRE_FIRST && gf <= GHOST_HG_FIRE_LAST;
}

/* May a NEW transaction be admitted right now?  Only while the server's own
 * weapon is READY (idle frames): a press landing inside the FIRING sequence
 * of the previous grenade is latched by the server and starts the next
 * sequence LATER - predicting its pin at the raw press played the countdown
 * up to a second early, over a grenade already lying on the ground (PO,
 * 2026-08-06 evening).  An empty stat blocks the no-ammo phantom. */
static bool ghost_hg_can_admit_(void)
{
    int gf = cl.frame.ps.gunframe;
    if (gf != 0 && gf < GHOST_HG_FIRE_LAST + 1)
        return false;
    if (cl.frame.ps.stats[STAT_AMMO] <= 0)
        return false;
    return true;
}

/* How long an admitted transaction may wait for ANY server evidence of the
 * firing sequence (gunframe entering 1..15, or the authoritative pin).  The
 * server latches a press within one 100 ms frame; with RTT and jitter on
 * top, 900 ms of silence means the press never became a grenade. */
#define GHOST_HG_PHANTOM_MS  900

static void ghost_hg_cycle_reset_(const char *why)
{
    if (hg_cycle.active && cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.hg: cycle %d reset (%s)\n", hg_cycle.serial, why);
    /* Retract the predicted countdown if it is still sounding: a reset means
     * the prediction no longer describes anything real (phantom press, death,
     * weapon switch, guard) or the authoritative cue has taken over the
     * channel (then this is a no-op - the channel no longer carries the pin
     * sfx).  Only OUR pin on OUR entity is touched. */
    if (hg_cycle.active && hg_cycle.pin_played && ghost_sfx_hg_pin)
        S_StopChannelSound(cl.frame.clientNum + 1, CHAN_WEAPON,
                           ghost_sfx_hg_pin);
    memset(&hg_cycle, 0, sizeof(hg_cycle));
}

/* Expire per-event ownership and retire a finished cycle.  Ownership that
 * outlives its deadline is dropped so a late authoritative cue plays audibly
 * (truth wins) instead of being swallowed by a stale claim. */
static void ghost_hg_cycle_tick_(void)
{
    if (!hg_cycle.active)
        return;
    if (hg_cycle.pin_pending && cls.realtime > hg_cycle.pin_deadline) {
        hg_cycle.pin_pending = false;
        if (cl_predict_debug && cl_predict_debug->integer >= 2)
            Com_Printf("GHOST.hg t=%u: pin ownership EXPIRED (deadline %u)\n",
                       cls.realtime, hg_cycle.pin_deadline);
    }
    /* Server acceptance evidence: the snapshot entered the FIRING sequence
     * (or the authoritative pin was consumed - see the suppression path). */
    if (!hg_cycle.server_fired && ghost_hg_server_firing_())
        hg_cycle.server_fired = true;
    /* A press the server never turned into a grenade is a PHANTOM: the
     * predicted countdown describes nothing.  Retract it - sound included -
     * instead of letting a 3.4 s cue play over an empty hand. */
    if (!hg_cycle.server_fired
        && cls.realtime - hg_cycle.admit_time > GHOST_HG_PHANTOM_MS) {
        ghost_hg_cycle_reset_("phantom press - the server never fired");
        return;
    }
    /* The transaction normally closes when the authoritative throw cue is
     * observed (normal throw or in-hand detonation).  The guard is the
     * bounded backstop for a lost packet or a rejected fire, so a stale
     * cycle can never wedge admission forever. */
    if (cls.realtime > hg_cycle.guard_deadline)
        ghost_hg_cycle_reset_("transaction guard elapsed");
}

static bool ghost_weapon_is_hg(void)
{
    return ghost_resolve_weapon(NULL) == GW_GRENADES;
}

/*
 * Returns true if the svc_sound for the hand grenade PIN should be suppressed
 * because the ghost already played it (exactly-once ownership).  The THROW is
 * never suppressed: it is the final transaction marker and always plays.
 * Called from the parse.c svc_sound handler for the local player entity.
 */
bool GhostHG_SuppressSound(int entity, int channel, int sound_index)
{
    if (entity != cl.frame.clientNum + 1)
        return false;
    // Server sends both cues on CHAN_WEAPON; the predicted pin also plays on
    // CHAN_WEAPON now.  CHAN_VOICE is still accepted for mods that move them.
    if (channel != CHAN_VOICE && channel != CHAN_WEAPON)
        return false;

    bool pin = ghost_hg_pin_cs_idx >= 0
            && sound_index == ghost_hg_pin_cs_idx;
    bool thrown = ghost_hg_throw_cs_idx >= 0
               && sound_index == ghost_hg_throw_cs_idx;
    if (!pin && !thrown)
        return false;

    /* This is an authoritative local-player cue, not a prediction feature.
     * Refresh at both pin and actual throw so the ownership clock follows the
     * server's delayed gunframe sequence rather than the earlier input edge. */
    vec3_t fire_start, fire_fwd;
    VectorCopy(cl.predicted_origin, fire_start);
    fire_start[2] += cl.frame.ps.viewoffset[2];
    AngleVectors(cl.predicted_angles, fire_fwd, NULL, NULL);
    CL_RefreshLocalImpactCtx(WSG_HANDGRENADE, fire_start, fire_fwd);

    if (!cl_predict_hand_grenades || !cl_predict_hand_grenades->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;

    ghost_hg_cycle_tick_();

    if (pin) {
        if (hg_cycle.active && hg_cycle.pin_pending) {
            hg_cycle.pin_pending = false;   /* consumed exactly once */
            hg_cycle.server_fired = true;   /* the pin IS the firing sequence */
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("GHOST.hg t=%u: cycle %d pin SUPPRESSED\n",
                           cls.realtime, hg_cycle.serial);
            ghost_hg_cycle_tick_();
            return true;
        }
        if (cl_predict_debug && cl_predict_debug->integer >= 2)
            Com_Printf("GHOST.hg t=%u: server pin PASSED (%s)\n", cls.realtime,
                       hg_cycle.active ? "not owed" : "no cycle");
        return false;
    }
    if (thrown) {
        /* NEVER suppressed: the ghost predicts no throw.  The authoritative
         * cue plays on the server's own timeline (a mash is one continuous
         * hold there) and CLOSES the transaction - normal throw and in-hand
         * detonation alike - so the next real press may open a new one. */
        if (cl_predict_debug && cl_predict_debug->integer >= 2)
            Com_Printf("GHOST.hg t=%u: server throw PASSED (%s)\n", cls.realtime,
                       hg_cycle.active ? "closes the transaction" : "no cycle");
        if (hg_cycle.active) {
            /* The throw is the LATER and FINAL marker of the transaction: it
             * must close the cycle even when the pin acknowledgement was
             * lost, expired late or arrived out of order.  Any stale pin
             * ownership is annulled here - a late authoritative pin then
             * simply plays audibly (fail-open), it is never re-owned.
             * Gating this on !pin_pending wedged admission until the guard
             * after a lost pin (Codex B4, 2026-08-06). */
            if (hg_cycle.pin_pending
                && cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("GHOST.hg t=%u: stale pin ownership annulled\n",
                           cls.realtime);
            ghost_hg_cycle_reset_("authoritative throw closed the transaction");
        }
        return false;
    }
    return false;
}

/* =========================================================================
 * HYPERBLASTER GHOST
 *
 * Fires continuously while attack is held, one bolt per GHOST_HB_INTERVAL ms.
 * Uses count-based MZ_HYPERBLASTER suppression (same approach as chaingun):
 *   - each ghost tick increments hb_mz_suppress_count
 *   - each server MZ_HYPERBLASTER decrements and suppresses if count > 0
 *   - count reset to 0 on button release (trailing server events play normally)
 * ========================================================================= */

#define GHOST_HB_INTERVAL   100     /* ms: one bolt per server frame */
/* =========================================================================
 * Hyperblaster rotating muzzle offset (server-matching)
 *
 * The server's Weapon_HyperBlaster_Fire() computes a per-shot rotating
 * offset based on gunframe:
 *   rotation = (gunframe - 5) * (PI / 3)
 *   offset[0] = -4 * sin(rotation)   (forward axis)
 *   offset[2] = 4 * cos(rotation)    (up/Z axis)
 * added to the base muzzle (24, 8, viewheight-8).
 *
 * Fire frames are 6..11 (6 steps, 60 degrees each = full 360 rotation).
 * Our base already includes viewoffset, so up base = -8.
 * ========================================================================= */

#define HB_MUZZLE_BASE_FWD   24.0f
#define HB_MUZZLE_BASE_RIGHT  8.0f
#define HB_MUZZLE_BASE_UP    -8.0f
#define HB_FIRE_FRAME_FIRST    6
#define HB_FIRE_FRAME_LAST    11

/* Local predicted HB fire phase: tracks which fire frame (6..11) the
 * NEXT predicted shot corresponds to. Resyncs from authoritative
 * ps.gunframe when it's inside the fire loop. */
static int ghost_hb_fire_phase = HB_FIRE_FRAME_FIRST;

/* Compute the server-matching rotating muzzle offsets for a given
 * HB fire frame (6..11). */
static void ghost_hb_rotating_offsets(int fire_frame,
                                       float *out_fwd,
                                       float *out_right,
                                       float *out_up)
{
    float rotation = (float)(fire_frame - 5) * (M_PIf / 3.0f);
    *out_fwd   = HB_MUZZLE_BASE_FWD + (-4.0f * sinf(rotation));
    *out_right = HB_MUZZLE_BASE_RIGHT;
    *out_up    = HB_MUZZLE_BASE_UP + (4.0f * cosf(rotation));
}

/* Advance the local HB phase tracker after each predicted shot. */
static void ghost_hb_advance_phase(void)
{
    ghost_hb_fire_phase++;
    if (ghost_hb_fire_phase > HB_FIRE_FRAME_LAST)
        ghost_hb_fire_phase = HB_FIRE_FRAME_FIRST;
}

/* Resync the local phase from authoritative ps.gunframe if it's in
 * the HB fire loop (6..11). Called before each predicted shot. */
static void ghost_hb_resync_phase(void)
{
    int srv = cl.frame.ps.gunframe;
    if (srv >= HB_FIRE_FRAME_FIRST && srv <= HB_FIRE_FRAME_LAST)
        ghost_hb_fire_phase = srv;
}

/* Predicted hyperblaster bolt (beta 0.96 alexj/proto follow-up part 3).
 *
 * Round 1 root cause: pre-follow-up `ghost_hb_spawn()` only started the
 * fire sound, muzzle flash and a (useless) gun animation step. There was
 * no predicted projectile path — the visible bolt had to wait for the
 * real server `EF_HYPERBLASTER` entity to arrive ~RTT/2 ms later, which
 * is exactly the "слышу очередь, но пули не вижу" AlexJ reported.
 *
 * Round 1 fix added a ghost pool + exact-entnum handoff through
 * `EF_HYPERBLASTER` matching. That fixed the visible-first-bolt problem
 * but produced a new symptom: two parallel bolt streams (ours + server's)
 * during sustained fire.
 *
 * Round 2 (architecture answer from ChatGPT) identified the deeper root
 * cause: **vanilla player hyperblaster does not set EF_HYPERBLASTER on
 * every bolt**. Only the bolts spawned on fire-frames 6 and 9 get the
 * effect bit; the rest of the firing-loop bolts go out with `effects == 0`
 * but the same projectile model (`models/objects/laser/tris.md2`). So
 * the old `EF_HYPERBLASTER`-gated handoff and suppression paths were
 * completely blind to about half of our own server stream, leaving it
 * to render in parallel with our ghost stream.
 *
 * Round 2 architecture (Option Epsilon):
 *
 *   1. **Classify by projectile model + local burst correlation**, not
 *      by `EF_HYPERBLASTER`. `Ghost_IsHBServerCandidate(state, origin)`
 *      returns true when:
 *        - cl_predict_hyperblaster is on
 *        - cl_predict_debug is off
 *        - the entity's modelindex resolves to `laser/tris.md2`, OR the
 *          entity carries EF_HYPERBLASTER / EF_BLUEHYPERBLASTER as a
 *          shortcut
 *        - we have fired a local HB ghost within the last
 *          `GHOST_HB_LOCAL_BURST_MS` window (otherwise it cannot be ours)
 *        - the entity origin is close to one of our recent ghost's
 *          spawn_origin OR inside its forward corridor
 *
 *   2. **FIFO matching** in `ghost_hb_try_handoff()`. Maintain a
 *      monotonic `seq` on each local ghost. When a new candidate server
 *      entity passes the classifier, assign it to the oldest unmatched
 *      local ghost (smallest seq). This is more stable than
 *      nearest-distance matching when multiple bolts are in flight.
 *
 *   3. **Exact-entnum suppression** is authoritative after match. A
 *      narrow first-frame proximity fallback catches the tiny window
 *      between the server entity arriving and `Ghost_TryHandoff()`
 *      running on it.
 *
 * Pool size is 16 because the HB fires every 100 ms while attack is
 * held — at 150 ms RTT you can easily have 2-3 unmatched ghost bolts in
 * flight at once, and the rail-ghost-style 4-entry pool would overflow
 * during steady fire.
 */
#define MAX_GHOST_HB_BOLTS          16
#define GHOST_HB_BOLT_SPEED         1000.0f     /* units / sec */
#define GHOST_HB_BOLT_TIMEOUT       1500        /* ms */
#define GHOST_HB_BOLT_HANDOFF_TIME  400         /* ms: match window for handoff */
#define GHOST_HB_LOCAL_BURST_MS     500         /* ms: candidate classifier window */
#define GHOST_HB_SPAWN_PROXIMITY    384.0f      /* u: server entity near ghost spawn_origin */
#define GHOST_HB_CORRIDOR_LEN       2048.0f     /* u: length of the shot-line corridor */
#define GHOST_HB_CORRIDOR_WIDTH      64.0f      /* u: perpendicular dist from shot line */
#define GHOST_HB_FALLBACK_DIST      128.0f      /* u: first-frame suppress fallback radius */

typedef struct {
    bool        active;         /* renders model */
    bool        suppressing;    /* suppresses real entity; outlives active briefly after handoff */
    vec3_t      origin;
    vec3_t      prev_origin;
    vec3_t      spawn_origin;   /* muzzle pos at fire time (handoff matching) */
    vec3_t      velocity;
    vec3_t      forward;        /* normalized aim direction (for handoff dir check) */
    unsigned    spawn_time;
    unsigned    last_update;
    unsigned    seq;            /* round-2: monotonic per-session counter for FIFO matching */
    int         handoff_entnum; /* 0 = not yet matched */
    /* Part 3: predicted BSP hit — traced once at spawn (same philosophy
     * as the rocket ghost). Lets us stop the bolt at the wall, spawn a
     * local impact effect, and later suppress the duplicate server
     * TE_BLASTER / TE_BLASTER2 temp entity. */
    bool        has_hit;        /* trace found a BSP hit point */
    bool        impacted;       /* local impact FX already spawned */
    bool        server_impacted;
    unsigned    impact_time;
    float       hit_dist_sq;    /* squared distance from spawn_origin to hit */
    vec3_t      hit_pos;        /* world position of predicted BSP impact */
    vec3_t      hit_normal;     /* surface normal at impact (for particle dir) */
} ghost_hb_bolt_t;

static ghost_hb_bolt_t  ghost_hb_bolts[MAX_GHOST_HB_BOLTS];
static qhandle_t        ghost_mod_hb_bolt;      /* blaster/HB bolt model */
static unsigned         ghost_hb_next_seq;      /* round-2: monotonic counter, increments per spawn */
static int              ghost_hb_laser_mod_idx; /* round-2: cached configstring index for laser/tris.md2 */

static cvar_t    *cl_predict_hyperblaster;
static qhandle_t  ghost_sfx_hb_fire;
static unsigned   last_hb_spawn;
static int        hb_mz_suppress_count;

/* Invalidate bindings before a reused server slot can match an older shot.
 * Keep recent impact evidence for TE ordering, but never re-pair that old flight. */
static void ghost_projectile_forget_entity(int entnum)
{
    for (int i = 0; i < MAX_GHOSTS; i++) {
        ghost_t *g = &ghosts[i];
        if (g->handoff_entnum != entnum)
            continue;
        g->handoff_entnum = 0;
        g->suppressing = false;
        g->active = false;
    }
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (b->handoff_entnum != entnum)
            continue;
        b->handoff_entnum = 0;
        b->suppressing = false;
        b->active = false;
    }
}

bool GhostHB_ShouldSuppressImpact(const vec3_t pos)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer ||
        (cl_predict_debug && cl_predict_debug->integer && cl_predict_debug->integer < 3))
        return false;
    ghost_hb_bolt_t *best = NULL;
    float best_dist = FLT_MAX;
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->seq || (!b->active && !b->suppressing && !b->impacted) ||
            !ghost_projectile_impact_candidate(b->has_hit, b->server_impacted,
                b->impacted, b->impact_time, b->spawn_time, b->hit_dist_sq,
                GHOST_HB_BOLT_SPEED, b->hit_pos, pos, 96.0f))
            continue;
        float d = DistanceSquared(b->hit_pos, pos);
        if (d < best_dist || (d == best_dist && best && b->seq < best->seq)) {
            best = b;
            best_dist = d;
        }
    }
    if (!best)
        return false;
    bool already_played = best->impacted;
    best->server_impacted = true;
    best->active = false;
    if (!best->handoff_entnum || ghost_projectile_entity_gone(best->handoff_entnum)) {
        best->suppressing = false;
        best->handoff_entnum = 0;
    }
    RocketDiag_Log("HB_IMPACT_RESOLVED", "seq=%u predicted_first=%d distance=%.3f",
                   best->seq, already_played, sqrtf(best_dist));
    return already_played;
}

static bool ghost_weapon_is_hb(void)
{
    return ghost_resolve_weapon(NULL) == GW_HYPERBLASTER;
}

static ghost_hb_bolt_t *ghost_hb_bolt_alloc(void)
{
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        if (!ghost_hb_bolts[i].active && !ghost_hb_bolts[i].suppressing &&
            (!ghost_hb_bolts[i].impacted || ghost_hb_bolts[i].server_impacted ||
             cls.realtime - ghost_hb_bolts[i].impact_time > 1000))
            return &ghost_hb_bolts[i];
    }
    /* Pool exhausted — steal the oldest entry. This should be rare in
     * practice because bolts expire after 1.5 s and the fire rate is
     * 100 ms per shot, capping in-flight count at ~15 at worst. */
    ghost_hb_bolt_t *oldest = &ghost_hb_bolts[0];
    for (int i = 1; i < MAX_GHOST_HB_BOLTS; i++) {
        if (ghost_hb_bolts[i].spawn_time < oldest->spawn_time)
            oldest = &ghost_hb_bolts[i];
    }
    return oldest;
}

static void ghost_hb_bolt_spawn(const vec3_t forward, const vec3_t right, const vec3_t up,
                                float fwd_off, float right_off, float up_off)
{
    /* Gate on the actual predict flag — sound/muzzle fire anyway for the
     * existing cvar semantics, but the visible bolt is opt-in. */
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return;

    vec3_t base, spawn_origin;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(spawn_origin, base, forward, right, up,
                         fwd_off, right_off, up_off);

    vec3_t velocity;
    VectorScale(forward, GHOST_HB_BOLT_SPEED, velocity);

    ghost_hb_bolt_t *b = ghost_hb_bolt_alloc();
    b->active         = true;
    b->suppressing    = true;
    b->spawn_time     = cls.realtime;
    b->last_update    = cls.realtime;
    b->handoff_entnum = 0;
    b->server_impacted = false;
    b->impact_time = 0;
    b->seq            = ++ghost_hb_next_seq;  /* monotonic FIFO key */
    VectorCopy(spawn_origin, b->origin);
    VectorCopy(spawn_origin, b->prev_origin);
    VectorCopy(spawn_origin, b->spawn_origin);
    VectorCopy(velocity, b->velocity);
    VectorCopy(forward, b->forward);

    /* Part 3: one-time BSP trace for the bolt's full trajectory.
     * Same conservative philosophy as rocket ghosts — BSP is static,
     * so the hit point won't change, and a single trace at spawn time
     * avoids per-frame cost and "skip thin walls at high dt" issues. */
    b->has_hit   = false;
    b->impacted  = false;
    if (cl.bsp) {
        vec3_t trace_end;
        VectorMA(spawn_origin, 8192.0f, forward, trace_end);
        trace_t tr;
        CL_Trace(&tr, spawn_origin, trace_end, vec3_origin, vec3_origin, MASK_SHOT);
        if (tr.fraction < 1.0f) {
            VectorCopy(tr.endpos, b->hit_pos);
            VectorCopy(tr.plane.normal, b->hit_normal);
            b->hit_dist_sq = DistanceSquared(spawn_origin, tr.endpos);
            b->has_hit     = true;
        }
    }
}

/* Round 2 (architecture answer): resolve the configstring model index for
 * the vanilla HB / blaster projectile. Used by the HB candidate classifier
 * to identify "is this server entity the laser-bolt projectile model?"
 * since vanilla player HB does not set EF_HYPERBLASTER on every bolt.
 *
 * Result is cached once found; returns 0 until it resolves, at which
 * point the classifier gracefully falls back to the effect-bit shortcut. */
static int ghost_hb_resolve_laser_mod_idx(void)
{
    if (ghost_hb_laser_mod_idx > 0)
        return ghost_hb_laser_mod_idx;
    for (int i = 1; i < cl.csr.max_models; i++) {
        const char *cs = cl.configstrings[cl.csr.models + i];
        if (!cs[0]) continue;
        if (!strcmp(cs, "models/objects/laser/tris.md2")) {
            ghost_hb_laser_mod_idx = i;
            return i;
        }
    }
    return 0;
}

/* Round 2: classify a server entity as "one of our own local HB stream
 * bolts". Returns true only when all of these hold:
 *
 *   1. cl_predict_hyperblaster is on
 *   2. cl_predict_debug is off (debug mode intentionally shows both streams)
 *   3. entity's projectile class matches — either the modelindex resolves
 *      to `models/objects/laser/tris.md2`, or the entity carries
 *      EF_HYPERBLASTER / EF_BLUEHYPERBLASTER as a fast path
 *   4. we fired a local HB ghost within GHOST_HB_LOCAL_BURST_MS — if we
 *      have no recent local burst at all, this cannot be ours
 *   5. the entity is spatially close to one of our recent ghost bolts,
 *      either within GHOST_HB_SPAWN_PROXIMITY of its `spawn_origin` or
 *      inside its forward corridor (length GHOST_HB_CORRIDOR_LEN,
 *      perpendicular width GHOST_HB_CORRIDOR_WIDTH)
 *
 * Rule (1-4) guards against classifying other players' bolts as ours.
 * Rule (5) is the spatial confirmation — without a recent local burst
 * spatially near the entity origin, it cannot be part of our own stream.
 *
 * Used by both:
 *   - `Ghost_TryHandoff()` / `ghost_hb_try_handoff()` at entity-parse time
 *   - `entities.c` suppress gate before `Ghost_ShouldSuppress()`
 */
bool Ghost_IsHBServerCandidate(const centity_state_t *state, const vec3_t origin)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return false;
    /* Debug modes 1-2: disable suppression so both streams are visible.
     * Debug mode 3: classifier runs normally but with verbose logging. */
    if (cl_predict_debug && cl_predict_debug->integer &&
        cl_predict_debug->integer < 3)
        return false;
    /* Part A3: bail out when local player is not actively alive. */
    if (cl.frame.ps.pmove.pm_type >= PM_DEAD)
        return false;

    /* Projectile-class check: laser-bolt model OR HB effect bits
     * (EF_HYPERBLASTER / EF_BLUEHYPERBLASTER). The effect-bit path is
     * kept as a fast shortcut — it's cheap, and some server HB bolts
     * do carry the effect bits even in vanilla. */
    int laser_idx = ghost_hb_resolve_laser_mod_idx();
    bool is_laser_model = (laser_idx > 0 && state->modelindex == laser_idx);
    bool has_hb_effect  =
        (state->effects & (EF_HYPERBLASTER | EF_BLUEHYPERBLASTER)) != 0;
    if (!is_laser_model && !has_hb_effect)
        return false;

    /* Local-burst window. Without a recent local HB ghost spawn, there's
     * no way this could be ours, so bail fast. */
    if (last_hb_spawn == 0)
        return false;
    if (cls.realtime - last_hb_spawn > GHOST_HB_LOCAL_BURST_MS)
        return false;

    /* Spatial confirmation: check each suppressing/active local bolt. We
     * accept the candidate if the server entity is close to any ghost's
     * spawn muzzle OR inside its forward corridor. */
    bool dbg3 = (cl_predict_debug && cl_predict_debug->integer >= 3);
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        const ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->suppressing && !b->active)
            continue;

        float dist = Distance(origin, b->spawn_origin);
        /* Near the spawn muzzle? */
        if (dist < GHOST_HB_SPAWN_PROXIMITY) {
            if (dbg3)
                Com_Printf("HB_CLASS: ACCEPT ent model=%d dist=%.1f slot=%d\n",
                           state->modelindex, dist, i);
            return true;
        }

        /* Inside the forward corridor? Project (origin - spawn_origin)
         * onto the ghost's forward direction to get the axial distance.
         * Must be positive (ahead of muzzle) and within corridor length.
         * Then check the perpendicular distance to the shot line. */
        vec3_t delta;
        VectorSubtract(origin, b->spawn_origin, delta);
        float along = DotProduct(delta, b->forward);
        if (along < 0.0f || along > GHOST_HB_CORRIDOR_LEN)
            continue;
        vec3_t axial;
        VectorMA(b->spawn_origin, along, b->forward, axial);
        if (Distance(origin, axial) < GHOST_HB_CORRIDOR_WIDTH)
            return true;
    }

    if (dbg3) {
        static unsigned last_reject;
        if (cls.realtime - last_reject > 200) {
            last_reject = cls.realtime;
            Com_Printf("HB_CLASS: REJECT model=%d eff=0x%x laser_idx=%d burst_age=%u active_ghosts=",
                       state->modelindex, state->effects,
                       ghost_hb_resolve_laser_mod_idx(),
                       last_hb_spawn ? cls.realtime - last_hb_spawn : 9999);
            int cnt = 0;
            for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
                if (ghost_hb_bolts[i].active || ghost_hb_bolts[i].suppressing)
                    cnt++;
            }
            Com_Printf("%d\n", cnt);
        }
    }

    return false;
}

static void ghost_hb_bolts_update(void)
{
    unsigned now = cls.realtime;

    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (ghost_projectile_entity_gone(b->handoff_entnum)) {
            b->suppressing = false;
            b->handoff_entnum = 0;
        }
        if (!b->active && !b->suppressing)
            continue;

        if (now - b->spawn_time > GHOST_HB_BOLT_TIMEOUT) {
            b->active      = false;
            b->suppressing = false;
            continue;
        }

        if (!b->active)
            continue;

        float dt = (float)(now - b->last_update) * 0.001f;
        VectorCopy(b->origin, b->prev_origin);
        VectorMA(b->origin, dt, b->velocity, b->origin);
        b->last_update = now;

        /* Part 3: check if the bolt has reached its predicted BSP hit
         * point. If so, stop rendering the flying bolt and spawn a local
         * impact effect (particles + explosion glow + sound via the
         * TE_BLASTER-compatible helper in tent.c). */
        if (!b->impacted && b->has_hit) {
            float dist_sq = DistanceSquared(b->spawn_origin, b->origin);
            if (dist_sq >= b->hit_dist_sq) {
                b->impacted = true;
                b->impact_time = now;
                b->active   = false;   /* stop rendering flying bolt */
                /* suppressing stays true — real entity must not appear */
                CL_GhostHBImpact(b->hit_pos, b->hit_normal);
            }
        }
    }
}

static void ghost_hb_bolts_add_to_scene(void)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return;
    if (!ghost_mod_hb_bolt)
        return;

    /* Q2PRO-X weapon parts visibility — skip predicted HB bolt visual
     * when own-predicted projectile component is hidden. Bolt bookkeeping
     * (suppressing, handoff, impact) stays active; only the visual is
     * gated, so the server copy behavior is governed by the normal
     * WFX_DecideServerOwn path in entities.c / tent.c. */
    if (!WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_PROJECTILE))
        return;

    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        const ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->active)
            continue;

        entity_t ent;
        memset(&ent, 0, sizeof(ent));
        ent.model    = ghost_mod_hb_bolt;
        ent.frame    = 0;
        ent.oldframe = 0;
        ent.backlerp = 0.0f;
        ent.alpha    = 1.0f;
        ent.skinnum  = 0;
        ent.flags    = RF_FULLBRIGHT | RF_NOSHADOW | RF_Q2PX_PROJECTILE;
        VectorCopy(b->origin, ent.origin);
        VectorCopy(b->prev_origin, ent.oldorigin);
        vectoangles2(b->velocity, ent.angles);
        V_AddEntity(&ent);
        V_AddLight(b->origin, 150, 1.0f, 1.0f, 0.0f);
    }
}

/* Round 2 (architecture answer): FIFO handoff.
 *
 * The caller is expected to have already run `Ghost_IsHBServerCandidate()`
 * and confirmed the entity is plausibly ours. This function just picks
 * which of our local ghost bolts it belongs to, by assigning the
 * entity's entnum to the **oldest unmatched** local ghost (smallest
 * `seq`) that has not yet been handed off. The nearest-distance match
 * from round 1 was unstable with ~10 bolts in flight and produced
 * wrong pairings that led to visible parallel streams; FIFO uses the
 * same firing order on both sides (local spawn order == server spawn
 * order in a single-threaded server loop) so pairings are deterministic.
 *
 * A spatial sanity check is still applied — the server origin must be
 * within GHOST_HB_SPAWN_PROXIMITY of the chosen ghost's spawn_origin.
 * This catches the narrow case of "we were firing HB but the incoming
 * entity is actually a blaster bolt from someone else who happened to
 * pass `Ghost_IsHBServerCandidate` via a corridor test against our
 * stale ghosts". */
static void ghost_hb_try_handoff(const centity_state_t *state)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return;

    unsigned now = cls.realtime;
    ghost_hb_bolt_t *oldest = NULL;
    unsigned oldest_seq = UINT_MAX;

    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->suppressing || b->handoff_entnum)
            continue;
        if (now - b->spawn_time > GHOST_HB_BOLT_HANDOFF_TIME)
            continue;
        /* Sanity spatial check — server must be within the same corridor
         * we accepted at the classifier stage. Uses the same proximity
         * constant as the classifier so the two stages can't disagree. */
        if (Distance(state->origin, b->spawn_origin) > GHOST_HB_SPAWN_PROXIMITY)
            continue;
        if (b->seq < oldest_seq) {
            oldest_seq = b->seq;
            oldest = b;
        }
    }

    if (oldest) {
        oldest->handoff_entnum = state->number;
        if (cl_predict_debug && cl_predict_debug->integer >= 2) {
            Com_Printf("HB.handoff: entnum=%d seq=%u dist=%.1f effects=0x%x model=%d\n",
                       state->number, oldest_seq,
                       Distance(state->origin, oldest->spawn_origin),
                       state->effects, state->modelindex);
        }
    } else if (cl_predict_debug && cl_predict_debug->integer >= 3) {
        /* No match found — log why. */
        int total = 0, already = 0, timed_out = 0, too_far = 0;
        for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
            ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
            if (!b->suppressing) continue;
            total++;
            if (b->handoff_entnum) { already++; continue; }
            if (now - b->spawn_time > GHOST_HB_BOLT_HANDOFF_TIME) { timed_out++; continue; }
            float d = Distance(state->origin, b->spawn_origin);
            if (d > GHOST_HB_SPAWN_PROXIMITY) { too_far++; continue; }
        }
        Com_Printf("HB.handoff FAIL: ent=%d total=%d already=%d timed=%d far=%d\n",
                   state->number, total, already, timed_out, too_far);
    }
}

/* Round 2 (architecture answer): exact-entnum suppression is authoritative;
 * a narrow first-frame proximity fallback catches the single-tick window
 * between "server entity arrives" and "ghost_hb_try_handoff runs on it".
 *
 * The old round 1 version was `EF_HYPERBLASTER`-gated in the caller and
 * used a broad proximity check as the primary mechanism. Rejected per
 * the architecture review: the entity-bit gate missed effectless vanilla
 * HB bolts, and broad proximity suppressed other players' projectiles.
 *
 * New architecture:
 *   1. Caller (`entities.c` suppress gate OR `Ghost_ShouldSuppress()`)
 *      has already confirmed the entity is a local HB candidate via
 *      `Ghost_IsHBServerCandidate()`. So when we're called, we know the
 *      entity is plausibly ours.
 *   2. Primary: iterate all bolts, return true if any has
 *      `handoff_entnum == entnum`. This is the authoritative path after
 *      `ghost_hb_try_handoff()` has assigned the pairing.
 *   3. Fallback: if no exact entnum match, check that the classifier
 *      constraints still hold (recent local burst), then check if the
 *      server origin is very close to any of our suppressing/active
 *      ghosts' spawn_origin (GHOST_HB_FALLBACK_DIST = 128 u). This
 *      catches the single-frame window before TryHandoff runs.
 */
static bool ghost_hb_bolt_should_suppress(int entnum, const vec3_t origin)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return false;
    /* Debug 1-2: suppress disabled. Debug 3: suppress active + verbose. */
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;

    /* Primary: exact entnum match. Authoritative after handoff. When
     * suppressing a matched server entity, also update the ghost bolt's
     * position from the incoming server state so the visible ghost stays
     * close to the authoritative projectile (Part 3, TZ requirement 5).
     * This doesn't affect impact timing because the BSP hit trace was
     * computed at spawn; it only keeps the in-flight visual closer to
     * where the server says the entity is. */
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->suppressing && !b->active)
            continue;
        if (b->handoff_entnum && entnum == b->handoff_entnum) {
            /* Do NOT snap ghost origin to server origin here. The
             * rotating muzzle fix already matches the server's spawn
             * path. Snapping caused pre-handoff bolts (ghost path)
             * and post-handoff bolts (server-snapped path) to be at
             * different positions = visible two parallel streams. */
            return true;
        }
    }

    /* Narrow first-frame fallback. Require an active local burst (same
     * gate the classifier uses) and a tight radius around our spawn
     * muzzle. This is specifically for the narrow case where the parser
     * has not yet called Ghost_TryHandoff for this entnum — e.g.
     * ordering between parse and render on the same frame. */
    if (last_hb_spawn == 0)
        return false;
    if (cls.realtime - last_hb_spawn > GHOST_HB_LOCAL_BURST_MS)
        return false;

    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        const ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (!b->suppressing && !b->active)
            continue;
        if (Distance(origin, b->spawn_origin) < GHOST_HB_FALLBACK_DIST)
            return true;
    }
    if (cl_predict_debug && cl_predict_debug->integer >= 3) {
        static unsigned last_miss;
        if (cls.realtime - last_miss > 500) {
            last_miss = cls.realtime;
            int matched = 0, active = 0;
            for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
                if (ghost_hb_bolts[i].active || ghost_hb_bolts[i].suppressing) active++;
                if (ghost_hb_bolts[i].handoff_entnum) matched++;
            }
            Com_Printf("HB_SUPP: MISS ent=%d active=%d matched=%d burst_age=%u\n",
                       entnum, active, matched,
                       last_hb_spawn ? cls.realtime - last_hb_spawn : 9999);
        }
    }
    return false;
}

static void ghost_hb_spawn(void)
{
    ghost_fire_admitted_();
    last_hb_spawn = cls.realtime;
    hb_mz_suppress_count++;
    ghost_start_gun_anim();

    /* Resync local HB fire phase from authoritative gunframe if possible,
     * then compute the server-matching rotating muzzle offset. */
    ghost_hb_resync_phase();
    float hb_fwd, hb_right, hb_up;
    ghost_hb_rotating_offsets(ghost_hb_fire_phase, &hb_fwd, &hb_right, &hb_up);

    CL_AddPredictedWeaponMuzzleFX(MFLASH_BLAST,
        (const vec3_t) { hb_fwd, hb_right, hb_up },
        9.0f);

    /* Spawn the predicted hyperblaster bolt with the rotating offset. */
    {
        vec3_t fwd, right, up;
        AngleVectors(cl.predicted_angles, fwd, right, up);
        ghost_hb_bolt_spawn(fwd, right, up, hb_fwd, hb_right, hb_up);
    }

    ghost_hb_advance_phase();

    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire: hyperblaster t=%u\n", cls.realtime);
    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, ghost_sfx_hb_fire,
                 1.0f, ATTN_NORM, 0, WSG_HYPERBLASTER);

    // Record impact context for TE_BLASTER disambiguation.
    {
        vec3_t fire_start, fwd;
        VectorCopy(cl.predicted_origin, fire_start);
        fire_start[2] += cl.frame.ps.viewoffset[2];
        AngleVectors(cl.predicted_angles, fwd, NULL, NULL);
        CL_RecordLocalImpactCtx(WSG_HYPERBLASTER, fire_start, fwd);
        CL_AVFX_WeaponWaterImpactFireTrace(WSG_HYPERBLASTER, fire_start, fwd);
    }

    ghost_note_ammo_usage(1);   /* hyperblaster = 1 cell per tick */
}

/*
 * Count-based MZ suppression for hyperblaster: suppress exactly as many server
 * MZ_HYPERBLASTER events as ghost ticks fired this burst.
 * Call from effects.c CL_MuzzleFlash() for MZ_HYPERBLASTER.
 */
bool GhostHyperblaster_ShouldSuppressMZ(int entnum)
{
    if (!cl_predict_hyperblaster || !cl_predict_hyperblaster->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;
    if (entnum != cl.frame.clientNum + 1)
        return false;
    if (hb_mz_suppress_count <= 0)
        return false;
    hb_mz_suppress_count--;
    return true;
}

/* =========================================================================
 * MACHINEGUN GHOST
 *
 * Fires continuously while held (same timing as chaingun), but always 1 bullet
 * per tick — no spin-up/spin-down, no shot count variation.
 * Uses count-based MZ_MACHINEGUN suppression identical to chaingun.
 * Suppresses TE_GUNSHOT via direction check, same as chaingun.
 * ========================================================================= */

#define MG_HSPREAD      300.0f  /* DEFAULT_BULLET_HSPREAD */
#define MG_VSPREAD      500.0f  /* DEFAULT_BULLET_VSPREAD */
#define MG_TRACE_LEN    8192.0f
#define GHOST_MG_INTERVAL   100     /* ms: one bullet per server frame */
#define GHOST_MG_TIMEOUT    1500
#define GHOST_MG_DIR_DOT    0.5f

#define MG_MUZZLE_FORWARD   29.0f
#define MG_MUZZLE_RIGHT      9.7f
#define MG_MUZZLE_UP        -8.0f

#define MAX_GHOST_MG    8

typedef struct {
    bool        active;
    bool        suppress_done;
    vec3_t      muzzle;
    vec3_t      forward;
    unsigned    spawn_time;
    uint32_t    shot_seq;       /* PCE-1 shot identity */
} ghost_mg_t;

static ghost_mg_t   ghost_mgs[MAX_GHOST_MG];
static cvar_t      *cl_predict_machinegun;
static unsigned     last_mg_spawn;
static int          mg_mz_suppress_count;

static bool ghost_weapon_is_mg(void)
{
    return ghost_resolve_weapon(NULL) == GW_MACHINEGUN;
}

static ghost_mg_t *ghost_mg_alloc(void)
{
    for (int i = 0; i < MAX_GHOST_MG; i++)
        if (!ghost_mgs[i].active)
            return &ghost_mgs[i];
    ghost_mg_t *oldest = &ghost_mgs[0];
    for (int i = 1; i < MAX_GHOST_MG; i++)
        if (ghost_mgs[i].spawn_time < oldest->spawn_time)
            oldest = &ghost_mgs[i];
    return oldest;
}

static void ghost_mg_spawn(const vec3_t forward, const vec3_t right, const vec3_t up)
{
    ghost_fire_admitted_();
    vec3_t base, muzzle;
    VectorCopy(cl.predicted_origin, base);
    base[2] += cl.frame.ps.viewoffset[2];
    ghost_compute_muzzle(muzzle, base, forward, right, up,
                         MG_MUZZLE_FORWARD, MG_MUZZLE_RIGHT, MG_MUZZLE_UP);

    ghost_mg_t *g = ghost_mg_alloc();
    g->active        = true;
    g->suppress_done = false;
    g->spawn_time    = cls.realtime;
    g->shot_seq      = ghost_next_shot_seq_();
    VectorCopy(muzzle,  g->muzzle);
    VectorCopy(forward, g->forward);

    last_mg_spawn = cls.realtime;
    mg_mz_suppress_count++;
    ghost_start_gun_anim();

    // Record impact context for TE_GUNSHOT disambiguation.
    CL_RecordLocalImpactCtx(WSG_MACHINEGUN, muzzle, forward);

    if (cl.bsp) {
        float r = crand() * (MG_HSPREAD / 8192.0f) * MG_TRACE_LEN;
        float u = crand() * (MG_VSPREAD / 8192.0f) * MG_TRACE_LEN;
        ghost_cg_bullet(muzzle, forward, right, up, r, u, WSG_MACHINEGUN,
                        g->shot_seq, 0);
    }

    CL_AddPredictedWeaponMuzzleFX(MFLASH_MACHN,
        (const vec3_t) { MG_MUZZLE_FORWARD, MG_MUZZLE_RIGHT, MG_MUZZLE_UP },
        12.0f);

    char sndname[32];
    Q_snprintf(sndname, sizeof(sndname), "weapons/machgf%ib.wav", (Q_rand() % 5) + 1);
    qhandle_t sfx = S_RegisterSound(sndname);
    if (sfx)
        S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON, sfx, 1.0f, ATTN_NORM, 0, WSG_MACHINEGUN);

    ghost_note_ammo_usage(1);   /* machinegun = 1 bullet per tick */
}

/* The accepted machinegun matcher, typed (see the shotgun note above). */
static bool ghost_mg_reconcile_(const vec3_t impact, uint32_t *out_seq)
{
    if (cl_predict_debug->integer && cl_predict_debug->integer < 3)
        return false;
    if (!cl_predict_machinegun || !cl_predict_machinegun->integer)
        return false;

    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_MG; i++) {
        ghost_mg_t *g = &ghost_mgs[i];
        if (!g->active || g->suppress_done)
            continue;
        if (now - g->spawn_time > GHOST_MG_TIMEOUT)
            continue;
        vec3_t to_impact;
        VectorSubtract(impact, g->muzzle, to_impact);
        if (VectorNormalize(to_impact) < 1.0f
            || DotProduct(g->forward, to_impact) > GHOST_MG_DIR_DOT) {
            if (out_seq) *out_seq = g->shot_seq;
            return true;
        }
    }
    return false;
}

bool GhostMG_ShouldSuppressGunshot(void)
{
    return ghost_mg_reconcile_(te.pos1, NULL);
}

bool GhostMG_ShouldSuppressMZ(int entnum)
{
    if (!cl_predict_machinegun || !cl_predict_machinegun->integer)
        return false;
    if (cl_predict_debug && cl_predict_debug->integer
        && cl_predict_debug->integer < 3)
        return false;
    if (entnum != cl.frame.clientNum + 1)
        return false;
    if (mg_mz_suppress_count <= 0)
        return false;
    mg_mz_suppress_count--;
    return true;
}

static void ghost_mg_update(void)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_GHOST_MG; i++) {
        ghost_mg_t *g = &ghost_mgs[i];
        if (!g->active) continue;
        if (now - g->spawn_time > GHOST_MG_TIMEOUT)
            g->active = false;
        else if (now - g->spawn_time > GHOST_MG_TIMEOUT / 2)
            g->suppress_done = true;
    }
}

/* =========================================================================
 * PREDICTED GUN ANIMATION
 *
 * When a ghost fires, we immediately advance the weapon hand-model frame
 * so the fire animation starts without waiting for the server round-trip.
 * The server's ps->gunframe takes over as soon as it goes non-zero (i.e.
 * the server has confirmed the shot).
 * ========================================================================= */

#define GHOST_GUN_FRAME_MS  100     /* one animation frame every 100ms (10fps) */
#define GHOST_GUN_TIMEOUT   2000    /* give up if server doesn't confirm within 2s */
#define GHOST_GUN_MAX_FRAME 30      /* safety cap to prevent runaway */

static int      ghost_pred_gunframe;        /* 0 = inactive */
static unsigned ghost_pred_gun_fire_time;
static unsigned ghost_pred_gun_last_advance;
static unsigned ghost_last_fire_time;       /* for muzzleflash sound suppression */
static int      ghost_pred_gun_last_gunindex; /* track weapon switch to reset state */

/* Called from every weapon spawn function.
 *
 * Restored to the round-2 behavior. Each shot resets pred to frame 1,
 * which wins the `pred > ps->gunframe` gate in entities.c for single-shot
 * weapons during the tap window when the server is still at frame 0 or 1.
 *
 * Beta 0.96 alexj/proto follow-up Part 4 attempted to also give
 * continuous-fire weapons (CG/MG/HB) a visible predicted gunframe via
 * `pred = ps->gunframe + 1` recomputed every tick, but that approach is
 * principally broken for weapons with wrap-around fire loops: the
 * hyperblaster fire loop is `{6..11}` (wraps 11 → 6) and the machinegun
 * fire loop is `{4..5}` (wraps 5 → 4). When the server is at the last
 * frame of such a loop (e.g. HB srv=11), `pred = srv+1 = 12` renders a
 * post-fire / cooldown frame that does not belong to the fire loop at
 * all, producing visible broken animation. The chaingun fire loop
 * happens to be monotonically increasing inside a burst
 * (~6..21) so the +1 approach renders correctly, but the algorithm is
 * wrong in general — the client has no access to the per-weapon fire-
 * loop table that the server's `Weapon_Generic()` uses, so it cannot
 * know which frame is the wrap point.
 *
 * Part 4 is reverted; continuous-fire weapons now use the same
 * "pred=1 on each spawn" path as single-shot weapons. This is exactly
 * the round-2 behavior the user confirmed works correctly visually,
 * and the alexj/proto feedback about "sound runs ahead, firing not
 * happening" is addressed by Parts 1-3 (shared muzzle timing, local
 * displayed ammo prediction, HB visible bolt) which are the core fixes.
 * Continuous-fire gun animation prediction is deferred until a
 * per-weapon fire-loop descriptor is available on the client. */
static void ghost_start_gun_anim(void)
{
    ghost_pred_gunframe         = 1;
    ghost_pred_gun_fire_time    = cls.realtime;
    ghost_pred_gun_last_advance = cls.realtime;
    ghost_last_fire_time        = cls.realtime;
}

/* Advance the predicted frame.
 * Handoff to server is implicit: entities.c uses prediction only when
 * pred_frame > ps->gunframe (prediction is ahead of server).
 * Called from Ghost_FrameUpdate() each render frame. */
static void ghost_update_gun_anim(void)
{
    /* Detect weapon switch and reset predicted state so animation does
     * not leak across weapons. */
    int cur_gunindex = cl.frame.ps.gunindex & GUNINDEX_MASK;
    if (cur_gunindex != ghost_pred_gun_last_gunindex) {
        ghost_pred_gun_last_gunindex = cur_gunindex;
        ghost_pred_gunframe = 0;
    }

    if (!ghost_pred_gunframe)
        return;

    /* Option E step 5: don't advance predicted animation during ACTIVATE
     * phase or while a switch is pending. Prevents animation race where
     * predicted frames get ahead of server during weapon-up. */
    if (ghost_switch_pending) {
        ghost_pred_gunframe = 0;
        return;
    }
    {
        ghost_weapon_class_t wc = ghost_resolve_weapon(NULL);
        if (!ghost_fire_eligible(wc)) {
            ghost_pred_gunframe = 0;
            return;
        }
    }

    /* Timeout safety */
    if (cls.realtime - ghost_pred_gun_fire_time > GHOST_GUN_TIMEOUT) {
        ghost_pred_gunframe = 0;
        return;
    }

    /* Advance at GHOST_GUN_FRAME_MS per frame */
    if (cls.realtime - ghost_pred_gun_last_advance >= GHOST_GUN_FRAME_MS) {
        ghost_pred_gunframe++;
        ghost_pred_gun_last_advance += GHOST_GUN_FRAME_MS;
        if (ghost_pred_gunframe > GHOST_GUN_MAX_FRAME)
            ghost_pred_gunframe = 0;
    }
}

/*
 * Returns true if the MZ_* muzzleflash for this entity should be suppressed
 * because the ghost already played the fire sound and set the muzzle flash.
 * Only suppresses for the local player entity.
 */
bool Ghost_ShouldSuppressMuzzleFlash(int entnum)
{
    if (!ghost_last_fire_time)
        return false;
    if (entnum != cl.frame.clientNum + 1)
        return false;
    /* Suppress within the handoff window — server MZ arrives ~RTT/2 ms later */
    return (cls.realtime - ghost_last_fire_time) < 1200;
}

/*
 * Returns the predicted gun frame to use instead of ps->gunframe while the
 * ghost animation is active (ps->gunframe still 0, within timeout).
 * Also fills *out_lerp with the sub-frame blend fraction [0..1]:
 *   0.0 = at previous frame, 1.0 = fully at current frame.
 * Returns 0 when the ghost animation is inactive (caller uses server state).
 */
int Ghost_GetPredictedGunFrame(float *out_lerp)
{
    if (!ghost_pred_gunframe) {
        *out_lerp = 1.0f;
        return 0;
    }
    float frac = (float)(cls.realtime - ghost_pred_gun_last_advance)
                 / (float)GHOST_GUN_FRAME_MS;
    if (frac > 1.0f) frac = 1.0f;
    *out_lerp = frac;
    return ghost_pred_gunframe;
}

/* =========================================================================
 * LOCAL DISPLAYED AMMO PREDICTION
 *
 * Q2PRO-X beta 0.96 alexj/proto follow-up part 2. Proto's video explicitly
 * showed "звук идёт, патроны не уменьшаются" — the fire sound/impact are
 * already predicted locally but the HUD ammo count still waits for the
 * next server playerstate, which makes the whole predict layer feel
 * incomplete at the HUD level.
 *
 * Scope:
 *   - UI layer ONLY. This never touches cl.frame.ps.stats[STAT_AMMO], never
 *     affects game logic, never sends anything to the server.
 *   - Used by screen.c `anum` hud item and main.c `cl_ammo` macro, via
 *     CL_GetDisplayedAmmo().
 *   - Predicted usage is accumulated at each ghost_*_spawn() that consumes
 *     ammo and reconciled against incoming server playerstate.
 *
 * Reconcile rule:
 *   Delta = prev_server_ammo - curr_server_ammo (positive = server consumed)
 *   If delta > 0: the server has "caught up" to some of our local prediction,
 *                 subtract delta from pending (clamp to 0).
 *   If delta <= 0: pickup or no change — leave pending alone.
 *
 * Reset conditions:
 *   - weapon switch (gunindex change)
 *   - Ghost_Clear() (map change / disconnect / respawn)
 *   - ammo goes up (pickup): keep pending as the amount still "in flight"
 *
 * Intentional conservative behavior: on any weirdness we clamp to 0, which
 * means the HUD briefly shows the real server value — never a negative or
 * a phantom ammo count.
 * ========================================================================= */

static int      ghost_pred_ammo_usage;          /* shots predicted but not yet confirmed by server */
static int      ghost_pred_ammo_last_server;    /* last seen cl.frame.ps.stats[STAT_AMMO] */
static int      ghost_pred_ammo_last_gunindex;  /* last seen gunindex for reset-on-switch */
static bool     ghost_pred_ammo_valid;          /* false until first reconcile after Ghost_Clear */

static void ghost_ammo_reconcile(void)
{
    int cur_server_ammo = cl.frame.ps.stats[STAT_AMMO];
    int cur_gunindex    = cl.frame.ps.gunindex & GUNINDEX_MASK;

    /* First observation after clear / connect — just latch. */
    if (!ghost_pred_ammo_valid) {
        ghost_pred_ammo_last_server   = cur_server_ammo;
        ghost_pred_ammo_last_gunindex = cur_gunindex;
        ghost_pred_ammo_usage         = 0;
        ghost_pred_ammo_valid         = true;
        return;
    }

    /* Weapon switched — our predicted usage was for the old gun, drop it. */
    if (cur_gunindex != ghost_pred_ammo_last_gunindex) {
        ghost_pred_ammo_last_gunindex = cur_gunindex;
        ghost_pred_ammo_usage         = 0;
        ghost_pred_ammo_last_server   = cur_server_ammo;
        return;
    }

    /* Server ammo change — reconcile. Positive delta = server caught up
     * to some of our predicted consumption, subtract from pending. */
    int delta = ghost_pred_ammo_last_server - cur_server_ammo;
    if (delta > 0) {
        ghost_pred_ammo_usage -= delta;
        if (ghost_pred_ammo_usage < 0)
            ghost_pred_ammo_usage = 0;
    }
    /* Negative delta (pickup) leaves pending untouched. */
    ghost_pred_ammo_last_server = cur_server_ammo;
}

/* Called from every ghost_*_spawn() that actually consumes ammo on the
 * server. Cost is usually 1 (single shot) but can be higher for bursts
 * (chaingun 1/2/3 bullets per tick, super shotgun always 2).
 * Clamped to the current displayed value to avoid overshoot into negatives. */
static void ghost_note_ammo_usage(int cost)
{
    if (cost <= 0)
        return;
    if (!ghost_pred_ammo_valid)
        return;
    /* Clamp so (server_ammo - usage) never goes negative. */
    int headroom = ghost_pred_ammo_last_server - ghost_pred_ammo_usage;
    if (headroom <= 0)
        return;
    if (cost > headroom)
        cost = headroom;
    ghost_pred_ammo_usage += cost;
}

/* Effective ammo seen by the fire-admission gate.
 *
 * Returns `max(0, last_server_ammo - pending_predicted_usage)`.
 * Callers must have ensured `ghost_ammo_reconcile()` was run against
 * the current server frame first (the simulation path does this at the
 * top of `Ghost_OnFireCmd()`). Before the first reconcile the helper
 * conservatively returns 0, which disables ghost fire — the real
 * server state shows up within one tick of entering `ca_active`.
 *
 * This is the simulation-owned counterpart to `CL_GetDisplayedAmmo()`:
 * both read the same `ghost_pred_ammo_*` state, but this function is
 * the one the fire gate consults and has zero UI dependency. */
static int ghost_get_effective_ammo(void)
{
    if (!ghost_pred_ammo_valid)
        return 0;
    int eff = ghost_pred_ammo_last_server - ghost_pred_ammo_usage;
    return eff > 0 ? eff : 0;
}

/* Per-weapon admission gate: true iff the next shot of `cost` rounds
 * still fits under effective ammo. `cost` values come from the caller:
 *   shotgun/MG/HB/rocket/rail/GL = 1, SSG = 2, chaingun = 1/2/3 via
 *   ghost_cg_next_tick_cost(). */
static bool ghost_can_consume_ammo(int cost)
{
    if (cost <= 0)
        return true;
    return ghost_get_effective_ammo() >= cost;
}

/* Optional diagnostics at cl_predict_debug >= 3. Print only when the
 * cadence would have fired but the ammo gate refused — this is the
 * signal we were missing before the fix (the old raw STAT_AMMO guard
 * couldn't see pending predicted usage).
 *
 * Threshold is 3 (not 2) to match the Round 4c convention: modes 1/2
 * leave dev-mode "show both streams for comparison" intact (several
 * suppress-bail points — notably `GhostHyperblaster_ShouldSuppressMZ`
 * and `GhostMG_ShouldSuppressMZ` — short-circuit to `return false`
 * at any non-zero debug value, which lets server MZ events through
 * unsuppressed). Mode 3 is the "diagnostics ON + suppression still
 * active" mode (see Round 4c: `Ghost_IsHBServerCandidate`,
 * `Ghost_ShouldSuppress`, `ghost_hb_bolt_should_suppress` all use the
 * same `< 3` pattern), so putting AMMO.gate here avoids double-MZ /
 * double-fire visuals confusing the tester about what the ammo gate
 * is actually doing. */
static void ghost_ammo_gate_log_blocked(const char *weapon, int cost)
{
    if (!cl_predict_debug || cl_predict_debug->integer < 3)
        return;
    Com_Printf("AMMO.gate: weapon=%s cost=%d effective=%d server=%d pending=%d -> blocked\n",
               weapon, cost, ghost_get_effective_ammo(),
               ghost_pred_ammo_last_server, ghost_pred_ammo_usage);
}

/* Public — called from screen.c `anum` path and main.c `cl_ammo` macro.
 *
 * History: earlier versions of this function returned a client-side
 * predicted value (`server_ammo - ghost_pred_ammo_usage`) so the HUD
 * would drop immediately on each ghost fire, matching the classic
 * "звук идёт, патроны не уменьшаются" complaint from the 0.96 alexj/
 * proto video — where prediction made the fire sound/muzzle but the
 * HUD digit lagged behind.
 *
 * That eager-predicted HUD turned out to have a worse user-facing
 * failure mode once prediction was running well: on hold-fire or
 * paced pulse-clicks, `pending` accumulates up to `server_ammo`,
 * making `displayed = 0` while the server still has queued shots
 * to process. The user then sees the view-weapon animation cycling
 * through its fire loop (ps.gunframe is authoritative, not
 * suppressible) while the HUD reads 0 and every muzzle flash /
 * projectile / fire sound is silently suppressed by ghost
 * bookkeeping. The perception is "HUD says 0 but the gun keeps
 * firing", which is worse than the original "HUD lags a frame".
 *
 * Field report (2026-04-13) including an annotated condump showed:
 *   - 6 server MZ_HYPERBLASTER events — all correctly SUPPRESSED by
 *     `hb_mz_suppress_count`;
 *   - 410 server HB-bolt entity frames — all supp=1;
 *   - 0 server fire sounds issued;
 *   - yet the user still reports "он продолжает стрелять при 0 в HUD",
 *     with an explicit "only now i can stop from hyper" marker arriving
 *     ~600-700 ms after the HUD-zero marker — exactly the time it took
 *     for the server to drain its queued cells at 100 ms/cell.
 *
 * So the HUD now returns authoritative server ammo directly. The
 * `ghost_pred_ammo_*` tracker is still maintained and is still the
 * source of truth for `Ghost_OnFireCmd`'s effective-ammo admission
 * gate (that gate decides whether to admit another ghost fire, and
 * its correctness is independent of how the HUD is displayed). So
 * the gate continues to refuse ghost fire the moment local prediction
 * says "no more shots fit", while the HUD itself stays exactly in
 * step with what the server actually reports each playerstate —
 * which is what the user's view-weapon animation is also driven by,
 * so the two cannot visually disagree any more. */
int CL_GetDisplayedAmmo(void)
{
    /* Reconcile first — the tracker is still consumed by the fire
     * admission gate in Ghost_OnFireCmd (via ghost_get_effective_ammo)
     * so it must stay current. The simulation path already reconciles
     * every fire tick; this call keeps the state fresh on frames where
     * only the HUD draws (demo playback, menu, dead state). */
    ghost_ammo_reconcile();

    return cl.frame.ps.stats[STAT_AMMO];
}

/* =========================================================================
 * Adaptive ping gate — weapon-predict admission policy
 * ========================================================================= */

/*
 * Two-state dwell machine driven by cls.measure.ping.
 *
 * If cl_predict_ping_min_ms <= 0: gate is permanently open (legacy mode).
 *
 * If gate is CLOSED and ping >= min_ms continuously for dwell_sec: open.
 * If gate is OPEN   and ping <  min_ms continuously for dwell_sec: close.
 * Any sample that crosses back resets the pending-transition timer.
 *
 * Called once per render frame from Ghost_FrameUpdate().
 */
static void Ghost_UpdatePingGate(void)
{
    int min_ms = cl_predict_ping_min_ms ? cl_predict_ping_min_ms->integer : 0;

    if (min_ms <= 0) {
        /* Adaptive gating disabled: base gate always open, no timers. */
        ghost_ping_gate_base_open  = true;
        ghost_ping_candidate_start = 0;
    } else {
        /* Run the dwell machine on the BASE gate, always — independent of the
         * weapon master.  player predict uses the base gate directly, so it
         * must track current ping even when cl_predict_weapons_enable is off. */
        int cur_ping = cls.measure.ping;
        unsigned dwell_ms = (unsigned)(cl_predict_ping_dwell_sec->value * 1000.0f);

        if (!ghost_ping_gate_base_open) {
            /* Base CLOSED — looking to open (ping >= min_ms for dwell). */
            if (cur_ping >= min_ms) {
                if (ghost_ping_candidate_start == 0)
                    ghost_ping_candidate_start = cls.realtime;
                else if (cls.realtime - ghost_ping_candidate_start >= dwell_ms) {
                    ghost_ping_gate_base_open  = true;
                    ghost_ping_candidate_start = 0;
                }
            } else {
                ghost_ping_candidate_start = 0;
            }
        } else {
            /* Base OPEN — looking to close (ping < min_ms for dwell). */
            if (cur_ping < min_ms) {
                if (ghost_ping_candidate_start == 0)
                    ghost_ping_candidate_start = cls.realtime;
                else if (cls.realtime - ghost_ping_candidate_start >= dwell_ms) {
                    ghost_ping_gate_base_open  = false;
                    ghost_ping_candidate_start = 0;
                }
            } else {
                ghost_ping_candidate_start = 0;
            }
        }
    }

    /* Weapon admission gate = master AND base.  Derived here so every caller
     * (ghost_weapon_predict_enabled, Ghost_WeaponPredictGateOpen) sees the
     * correct combined state without re-checking the master cvar. */
    bool master = cl_predict_weapons_enable && cl_predict_weapons_enable->integer;
    ghost_ping_gate_open = master && ghost_ping_gate_base_open;
}

/*
 * Public read-only view of the adaptive gate state.
 * screen.c uses this to suppress weapon-predict tokens from the HUD
 * when the gate is closed.  Returns true when the gate is open (or
 * when adaptive gating is disabled via cl_predict_ping_min_ms = 0).
 */
bool Ghost_WeaponPredictGateOpen(void)
{
    return ghost_ping_gate_open;
}

/*
 * Returns the pure ping-gate state independent of the weapon master switch.
 * Used by player predict (predict_player.c pp_active()) so player predict
 * is gated on the same adaptive ping threshold + dwell as weapon predicts,
 * but is NOT silenced when cl_predict_weapons_enable = 0.
 */
bool Ghost_PingGateBaseOpen(void)
{
    return ghost_ping_gate_base_open;
}

/*
 * Richer runtime snapshot of the ping-gate state for the LAGHAX HUD
 * predict-row telemetry.  Fills *out with a point-in-time view of all
 * fields needed to render: missing-ping, opening countdown, closing
 * countdown, gate open, master off.  Safe to call every render frame.
 */
void Ghost_GetPingGateStatus(ghost_ping_gate_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    bool master  = cl_predict_weapons_enable && cl_predict_weapons_enable->integer;
    int  min_ms  = cl_predict_ping_min_ms  ? cl_predict_ping_min_ms->integer  : 0;
    float dwell_f = cl_predict_ping_dwell_sec ? cl_predict_ping_dwell_sec->value : 0.0f;

    out->master_enabled   = master;
    out->adaptive_enabled = (min_ms > 0);
    out->gate_open        = ghost_ping_gate_open;       /* master && base — weapons */
    out->gate_base_open   = ghost_ping_gate_base_open;  /* pure ping — player predict */
    out->ping_ms          = cls.measure.ping;
    out->min_ping_ms      = min_ms;
    out->dwell_ms         = (unsigned)(dwell_f * 1000.0f);

    /* missing_ping_ms: how many ms are still needed before the BASE gate can
     * even begin its opening dwell (only meaningful when base is CLOSED and
     * current ping is below the threshold). */
    if (!ghost_ping_gate_base_open && min_ms > 0 && cls.measure.ping < min_ms)
        out->missing_ping_ms = min_ms - cls.measure.ping;

    /* Candidate direction and remaining time — always on the BASE gate because
     * that is what the dwell machine advances.  opening/closing direction is
     * derived from ghost_ping_gate_base_open, not the master-aware gate. */
    if (ghost_ping_candidate_start != 0 && out->dwell_ms > 0) {
        unsigned elapsed = cls.realtime - ghost_ping_candidate_start;
        unsigned remain  = (elapsed < out->dwell_ms) ? (out->dwell_ms - elapsed) : 0;
        out->remaining_ms = remain;

        if (!ghost_ping_gate_base_open)
            out->opening_pending = true;
        else
            out->closing_pending = true;
    }

    /* any_raw_weapon_enabled: at least one per-weapon cvar is non-zero. */
    out->any_raw_weapon_enabled = (
        (cl_predict_rockets       && cl_predict_rockets->integer)       ||
        (cl_predict_railgun       && cl_predict_railgun->integer)       ||
        (cl_predict_shotgun       && cl_predict_shotgun->integer)       ||
        (cl_predict_super_shotgun && cl_predict_super_shotgun->integer) ||
        (cl_predict_machinegun    && cl_predict_machinegun->integer)    ||
        (cl_predict_chaingun      && cl_predict_chaingun->integer)      ||
        (cl_predict_blaster       && cl_predict_blaster->integer)       ||
        (cl_predict_grenades      && cl_predict_grenades->integer)      ||
        (cl_predict_hand_grenades && cl_predict_hand_grenades->integer) ||
        (cl_predict_hyperblaster  && cl_predict_hyperblaster->integer)
    );
}

/*
 * Per-admission helper: raw cvar must be on AND the ping gate must be open.
 * Only used for new-admission decisions inside Ghost_OnFireCmd.
 * Suppress / handoff functions bypass this and read raw cvars directly so
 * already-admitted in-flight state continues to function after a gate close.
 */
static inline bool ghost_weapon_predict_enabled(const cvar_t *raw_cvar)
{
    return raw_cvar && raw_cvar->integer && ghost_ping_gate_open;
}

/* =========================================================================
 * Shared lifecycle / dispatch
 * ========================================================================= */

static void Ghost_InitCvars(void)
{
    cl_predict_rockets           = Cvar_Get("cl_predict_rockets",           "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_railgun           = Cvar_Get("cl_predict_railgun",           "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_rockets_explosion = Cvar_Get("cl_predict_rockets_explosion", "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_shotgun           = Cvar_Get("cl_predict_shotgun",           "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_super_shotgun     = Cvar_Get("cl_predict_super_shotgun",     "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_chaingun          = Cvar_Get("cl_predict_chaingun",          "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_machinegun        = Cvar_Get("cl_predict_machinegun",        "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_blaster           = Cvar_Get("cl_predict_blaster",           "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_grenades          = Cvar_Get("cl_predict_grenades",          "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_hand_grenades     = Cvar_Get("cl_predict_hand_grenades",     "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_hyperblaster      = Cvar_Get("cl_predict_hyperblaster",      "1", CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_debug             = Cvar_Get("cl_predict_debug",             "0", CVAR_Q2PROXCFG_GLOBAL);

    cl_predict_weapons_enable = Cvar_Get("cl_predict_weapons_enable",  "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_ping_min_ms    = Cvar_Get("cl_predict_ping_min_ms",   "20", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_predict_ping_dwell_sec = Cvar_Get("cl_predict_ping_dwell_sec",  "5", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}


/* =========================================================================
 * HAND GRENADE TRANSACTION FIXTURE (ghost_hg_fixture)
 *
 * Asserting runtime harness for the grenade-cycle owner and the gain-parity
 * contract (research 2026-08-04 §2.7/§2.8).  Drives the REAL admission /
 * release / acknowledgement paths — no proxies.  Requires an active map with
 * hand grenades equipped (cheats 1; give grenades; use grenades) and
 * cl_predict_ping_min_ms 0 so the admission gate is open on a local server.
 * ========================================================================= */

static int hgfx_asserted, hgfx_failed;

static void hgfx_check_(bool ok, const char *name)
{
    hgfx_asserted++;
    if (!ok) {
        hgfx_failed++;
        Com_Printf("HGFIX FAIL: %s\n", name);
    } else {
        Com_Printf("HGFIX ok: %s\n", name);
    }
}

static void ghost_hg_fixture_f(void)
{
    if (cls.state != ca_active || cls.demo.playback) {
        Com_Printf("HGFIX: requires an active non-demo map\n");
        return;
    }
    hgfx_asserted = hgfx_failed = 0;

    int ent = cl.frame.clientNum + 1;

    /* --- preconditions (each one is part of the real contract) --- */
    hgfx_check_(ghost_weapon_is_hg(),
                "precondition: hand grenades equipped");
    hgfx_check_(ghost_weapon_predict_enabled(cl_predict_hand_grenades),
                "precondition: admission gate open (cl_predict_hand_grenades 1, ping gate)");
    hgfx_check_(ghost_sfx_hg_pin != 0 && ghost_sfx_hg_throw != 0,
                "precondition: pin/throw sounds registered");
    hgfx_check_(ghost_hg_pin_cs_idx >= 0 && ghost_hg_throw_cs_idx >= 0,
                "precondition: pin/throw configstrings cached");

    /* --- gain parity: the server svc_sound copies classify into the SAME
     *     weapon volume group as the explicitly tagged predicted copies --- */
    hgfx_check_(S_ClassifyWeaponSound("weapons/hgrena1b.wav") == WSG_HANDGRENADE,
                "parity: server pin cue classified WSG_HANDGRENADE");
    hgfx_check_(S_ClassifyWeaponSound("weapons/hgrent1a.wav") == WSG_HANDGRENADE,
                "parity: server throw cue classified WSG_HANDGRENADE");
    {
        cvar_t *other = Cvar_Get("s_other_volume", "50", 0);
        cvar_t *hgv   = Cvar_Get("s_weapon_handgrenade_volume", "50", 0);
        char keep_other[32], keep_hg[32];
        Q_strlcpy(keep_other, other->string, sizeof(keep_other));
        Q_strlcpy(keep_hg,    hgv->string,   sizeof(keep_hg));
        Cvar_Set("s_other_volume", "30");
        Cvar_Set("s_weapon_handgrenade_volume", "50");
        float g_pred = S_GetWeaponGain(WSG_HANDGRENADE);
        float g_srv  = S_GetWeaponGain(S_ClassifyWeaponSound("weapons/hgrena1b.wav"));
        hgfx_check_(g_pred == g_srv,
                    "parity: contrasting cvars, predicted and authoritative gain identical");
        hgfx_check_(g_srv != S_GetWeaponGain(WSG_NONE),
                    "parity: authoritative cue no longer rides s_other_volume");
        Cvar_Set("s_other_volume", keep_other);
        Cvar_Set("s_weapon_handgrenade_volume", keep_hg);
    }

    /* --- clean slate --- */
    ghost_hg_cycle_reset_("fixture start");
    Ghost_OnFireCmd(false, false);
    hgfx_check_(!hg_cycle.active, "start: no active cycle");

    /* --- one transaction, violent mash inside it --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active, "admit: rising edge admits a cycle");
    int serial1 = hg_cycle.serial;
    hgfx_check_(hg_cycle.pin_played && hg_cycle.pin_pending,
                "admit: exactly one predicted pin, ownership claimed once");
    for (int i = 0; i < 10; i++) {              /* 10 rapid press/release pairs */
        Ghost_OnFireCmd(false, false);
        Ghost_OnFireCmd(true, true);
    }
    Ghost_OnFireCmd(false, false);
    hgfx_check_(hg_cycle.serial == serial1,
                "mash: 10 press/release bounces admit NO new transaction");
    hgfx_check_(hg_cycle.released,
                "mash: the release is noted once, NO predicted throw exists");

    /* --- exactly-once authoritative pin acknowledgement --- */
    hgfx_check_(GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx),
                "ack: authoritative pin consumed (suppressed)");
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx),
                "ack: a second authoritative pin PASSES (single-use ownership)");

    /* --- the authoritative throw is NEVER suppressed and closes the cycle --- */
    hgfx_check_(hg_cycle.active,
                "close: the transaction stays open until the server finishes it");
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx),
                "close: the authoritative throw PASSES (audible on the server's timeline)");
    hgfx_check_(!hg_cycle.active,
                "close: the authoritative throw closed the transaction");

    /* --- distinct serials for genuinely consecutive transactions --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active && hg_cycle.serial == serial1 + 1,
                "serial: next admitted transaction gets a new serial");
    Ghost_OnFireCmd(false, false);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx);
    hgfx_check_(!hg_cycle.active, "serial: second transaction completes");

    /* --- B4: the throw closes the cycle even with pin ownership dangling --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active && hg_cycle.pin_pending,
                "b4: cycle admitted, pin acknowledgement still outstanding");
    int serial_b4 = hg_cycle.serial;
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx),
                "b4: the authoritative throw PASSES audibly");
    hgfx_check_(!hg_cycle.active,
                "b4: it closed the transaction despite the dangling pin claim");
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx),
                "b4: the annulled pin ownership never swallows a late pin");
    Ghost_OnFireCmd(false, false);
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active && hg_cycle.serial == serial_b4 + 1,
                "b4: the next rising edge is admitted immediately, new serial");
    Ghost_OnFireCmd(false, false);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx);

    /* --- bounded pin expiry: a stale claim never swallows a late real cue --- */
    Ghost_OnFireCmd(true, true);
    hg_cycle.pin_deadline = cls.realtime - 1;
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx),
                "expiry: late authoritative pin PASSES after the deadline");
    Ghost_OnFireCmd(false, false);
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx)
                && !hg_cycle.active,
                "expiry: the authoritative throw still closes the expired cycle");

    /* --- transaction guard: a lost throw packet cannot wedge admission --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active, "guard: cycle admitted");
    Ghost_OnFireCmd(false, false);
    hg_cycle.guard_deadline = cls.realtime - 1;
    Ghost_OnFireCmd(false, false);       /* any tick past the guard retires it */
    hgfx_check_(!hg_cycle.active,
                "guard: the bounded backstop retires a wedged transaction");
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active, "guard: admission is free again");
    Ghost_OnFireCmd(false, false);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx);

    /* --- admission gate: the server's weapon state is the admission truth --- */
    {
        int keep_gf = cl.frame.ps.gunframe;
        int16_t keep_ammo = cl.frame.ps.stats[STAT_AMMO];
        cl.frame.ps.gunframe = 8;               /* mid-FIRING of the previous one */
        Ghost_OnFireCmd(true, true);
        hgfx_check_(!hg_cycle.active,
                    "gate: a press inside the server FIRING sequence admits nothing");
        Ghost_OnFireCmd(false, false);
        cl.frame.ps.gunframe = keep_gf;
        cl.frame.ps.stats[STAT_AMMO] = 0;
        Ghost_OnFireCmd(true, true);
        hgfx_check_(!hg_cycle.active,
                    "gate: an empty ammo stat admits nothing (no-ammo phantom)");
        Ghost_OnFireCmd(false, false);
        cl.frame.ps.stats[STAT_AMMO] = keep_ammo;
    }

    /* --- phantom retraction: a press the server never turned into a grenade --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active && !hg_cycle.server_fired,
                "phantom: admitted, no server evidence yet");
    hg_cycle.admit_time = cls.realtime - (GHOST_HG_PHANTOM_MS + 100);
    Ghost_OnFireCmd(false, false);              /* any tick past the window */
    hgfx_check_(!hg_cycle.active,
                "phantom: retracted (countdown stopped) once the server stayed silent");
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active,
                "phantom: admission is free again after the retraction");
    hg_cycle.server_fired = true;               /* pretend the server accepted */
    Ghost_OnFireCmd(false, false);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx);
    (void)GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_throw_cs_idx);
    hgfx_check_(!hg_cycle.active, "phantom: the follow-up transaction completes");

    /* --- mandatory reset: death voids the transaction before the release --- */
    Ghost_OnFireCmd(true, true);
    hgfx_check_(hg_cycle.active, "reset: cycle admitted");
    {
        int keep_pm = cl.frame.ps.pmove.pm_type;
        cl.frame.ps.pmove.pm_type = PM_DEAD;
        Ghost_OnFireCmd(false, false);
        cl.frame.ps.pmove.pm_type = keep_pm;
    }
    hgfx_check_(!hg_cycle.active,
                "reset: death voids the transaction before the release edge");
    hgfx_check_(!GhostHG_SuppressSound(ent, CHAN_WEAPON, ghost_hg_pin_cs_idx),
                "reset: authoritative cue after death PASSES");

    ghost_hg_cycle_reset_("fixture end");
    Ghost_OnFireCmd(false, false);

    Com_Printf("HGFIX RESULT: %d asserted, %d failed\n", hgfx_asserted, hgfx_failed);
}

void Ghost_Init(void)
{
    Ghost_InitCvars();
    Ghost_Clear();
    Cmd_AddCommand("ghost_hg_fixture", ghost_hg_fixture_f);
    Cmd_AddCommand("rocketdiag", rocket_diag_command);
}

void Ghost_Clear(void)
{
    RocketDiag_Log("RESET", "prediction lifecycle cleared");
    Ghost_ContactLedgerClear();
    memset(ghosts,          0, sizeof(ghosts));
    memset(ghost_rails,     0, sizeof(ghost_rails));
    memset(ghost_shotguns,  0, sizeof(ghost_shotguns));
    memset(ghost_cgs,       0, sizeof(ghost_cgs));
    last_rocket_spawn       = 0;
    last_rail_spawn         = 0;
    last_sg_spawn           = 0;
    last_cg_spawn               = 0;
    cg_shot_count               = 0;
    cg_was_firing               = false;
    cg_mz_suppress_count        = 0;
    ghost_cg_spinup_supp_time   = 0;
    ghost_cg_spindown_supp_time = 0;
    ghost_cg_spinup_cs_idx      = -1;
    ghost_cg_spindown_cs_idx    = -1;
    memset(ghost_mgs,           0, sizeof(ghost_mgs));
    last_mg_spawn               = 0;
    mg_mz_suppress_count        = 0;
    last_blaster_spawn          = 0;
    last_grenade_spawn          = 0;
    last_hb_spawn               = 0;
    hb_mz_suppress_count        = 0;
    ghost_hg_cycle_reset_("ghost reset");
    hg_cycle_serial             = 0;
    ghost_hg_pin_cs_idx         = -1;
    ghost_hg_throw_cs_idx       = -1;
    prev_attacking              = false;
    ghost_fire_was_blocked       = false;
    ghost_fire_resume_pending    = false;
    ghost_pred_gunframe         = 0;
    /* Adaptive ping gate: start base gate open only when min_ms = 0 (legacy
     * mode).  When min_ms > 0 both gates start closed and open after the
     * dwell period once ping exceeds the threshold. */
    ghost_ping_gate_base_open   = (cl_predict_ping_min_ms && cl_predict_ping_min_ms->integer <= 0);
    {
        bool master = cl_predict_weapons_enable && cl_predict_weapons_enable->integer;
        ghost_ping_gate_open = master && ghost_ping_gate_base_open;
    }
    ghost_ping_candidate_start  = 0;
    ghost_pred_gun_fire_time    = 0;
    ghost_pred_gun_last_advance = 0;
    ghost_last_fire_time        = 0;
    ghost_pred_gun_last_gunindex = 0;
    /* Local displayed ammo prediction (beta 0.96 alexj/proto follow-up part 2). */
    ghost_pred_ammo_usage         = 0;
    ghost_pred_ammo_last_server   = 0;
    ghost_pred_ammo_last_gunindex = 0;
    ghost_pred_ammo_valid         = false;
    /* Hyperblaster ghost bolts (follow-up part 3). */
    memset(ghost_hb_bolts, 0, sizeof(ghost_hb_bolts));
    /* Round 2: reset the monotonic seq counter and the cached laser
     * model index. The laser model index is reset because map / mod
     * changes can renumber configstrings. */
    ghost_hb_next_seq     = 0;
    ghost_hb_laser_mod_idx = 0;
    /* Weapon-switch phase gate (Option E). */
    ghost_switch_pending  = false;
    ghost_switch_deferred = false;
    ghost_hb_fire_phase   = HB_FIRE_FRAME_FIRST;
    ghost_was_alive = false;
}

/*
 * Part A1: runtime projectile-ownership reset. Called on alive→dead and
 * dead→alive edges to prevent stale local ghost state from surviving
 * across death/respawn transitions. Lighter than Ghost_Clear() because
 * it doesn't wipe asset handles, cvar pointers, or configstring caches.
 *
 * Policy: all in-flight ghost projectile visuals disappear immediately
 * on death. Preventing stale cross-lifetime ownership bugs is more
 * important than preserving a ghost effect after the player has died.
 */
static void Ghost_RuntimeReset(const char *reason)
{
    if (cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.reset: %s t=%u\n", reason, cls.realtime);

    /* Every predicted-contact identity dies with the life it belonged to. */
    Ghost_ContactLedgerClear();

    /* Rocket ghosts */
    memset(ghosts, 0, sizeof(ghosts));
    last_rocket_spawn = 0;

    /* HB ghost bolts */
    memset(ghost_hb_bolts, 0, sizeof(ghost_hb_bolts));
    last_hb_spawn = 0;
    ghost_hb_next_seq = 0;
    /* Keep ghost_hb_laser_mod_idx — it's map-lifetime, not player-lifetime. */

    /* Rail / shotgun / chaingun / machinegun suppression windows */
    memset(ghost_rails, 0, sizeof(ghost_rails));
    last_rail_spawn = 0;
    memset(ghost_shotguns, 0, sizeof(ghost_shotguns));
    last_sg_spawn = 0;
    memset(ghost_cgs, 0, sizeof(ghost_cgs));
    last_cg_spawn = 0;
    cg_shot_count = 0;
    cg_was_firing = false;
    cg_mz_suppress_count = 0;
    memset(ghost_mgs, 0, sizeof(ghost_mgs));
    last_mg_spawn = 0;
    mg_mz_suppress_count = 0;

    /* Blaster / grenade / hand grenade — only stale-context state */
    last_blaster_spawn = 0;
    last_grenade_spawn = 0;
    hb_mz_suppress_count = 0;
    ghost_hg_cycle_reset_("stale context");

    /* Weapon switch phase gate + predicted animation */
    ghost_switch_pending  = false;
    ghost_switch_deferred = false;
    ghost_pred_gunframe   = 0;
    prev_attacking        = false;
    ghost_fire_was_blocked = false;
    ghost_fire_resume_pending = false;
    ghost_hb_fire_phase   = HB_FIRE_FRAME_FIRST;

    /* Sticky weapon resolver */
    sticky_class = GW_UNKNOWN;
    sticky_time = 0;

    /* Local impact attribution (tent.c ring buffer) — so stale
     * fire-context windows don't survive across death/respawn. */
    CL_ClearLocalImpactCtx();
}

void Ghost_RegisterAssets(void)
{
    ghost_mod_rocket   = R_RegisterModel("models/objects/rocket/tris.md2");
    ghost_sfx_fire     = S_RegisterSound("weapons/rocklf1a.wav");
    ghost_sfx_rocket_rack = S_RegisterSound("weapons/rocklr1b.wav");
    ghost_sfx_rail     = S_RegisterSound("weapons/railgf1a.wav");
    ghost_sfx_rail_rack = S_RegisterSound("weapons/railgr1b.wav");
    ghost_sfx_sg_fire  = S_RegisterSound("weapons/shotgf1b.wav");
    ghost_sfx_sg_rack  = S_RegisterSound("weapons/shotgr1b.wav");
    ghost_sfx_ssg_fire = S_RegisterSound("weapons/sshotf1b.wav");
    /* Ricochet sounds for chaingun bullet hits */
    ghost_sfx_ric1         = S_RegisterSound("world/ric1.wav");
    ghost_sfx_ric2         = S_RegisterSound("world/ric2.wav");
    ghost_sfx_ric3         = S_RegisterSound("world/ric3.wav");
    /* Chaingun spin-up / spin-down */
    ghost_sfx_cg_spinup    = S_RegisterSound("weapons/chngnu1a.wav");
    ghost_sfx_cg_spindown  = S_RegisterSound("weapons/chngnd1a.wav");

    /* Cache configstring indices for spin-up/spin-down suppression */
    ghost_cg_spinup_cs_idx   = -1;
    ghost_cg_spindown_cs_idx = -1;
    for (int i = 0; i < cl.csr.max_sounds; i++) {
        const char *cs = cl.configstrings[cl.csr.sounds + i];
        if (!cs[0]) continue;
        if (!Q_stricmp(cs, "weapons/chngnu1a.wav"))
            ghost_cg_spinup_cs_idx = i;
        else if (!Q_stricmp(cs, "weapons/chngnd1a.wav"))
            ghost_cg_spindown_cs_idx = i;
    }

    /* Blaster */
    ghost_sfx_blaster       = S_RegisterSound("weapons/blastf1a.wav");
    /* Grenade launcher */
    ghost_sfx_grenade_fire  = S_RegisterSound("weapons/grenlf1a.wav");
    ghost_sfx_grenade_rack  = S_RegisterSound("weapons/grenlr1b.wav");
    /* Hyperblaster */
    ghost_sfx_hb_fire       = S_RegisterSound("weapons/hyprbf1a.wav");
    /* Beta 0.96 follow-up part 3: predicted hyperblaster bolt model.
     * Same model as the server hyperblaster projectile path
     * (models/objects/laser/tris.md2) so the handoff is visually
     * invisible to the user. */
    ghost_mod_hb_bolt       = R_RegisterModel("models/objects/laser/tris.md2");
    /* Hand grenade */
    ghost_sfx_hg_pin        = S_RegisterSound("weapons/hgrena1b.wav");
    ghost_sfx_hg_throw      = S_RegisterSound("weapons/hgrent1a.wav");

    /* Map change / reconnect: any previous grenade transaction is void.
     * Ownership must never survive into a new server session. */
    ghost_hg_cycle_reset_("map change / reconnect");
    hg_cycle_serial = 0;

    /* Cache CS indices for hand grenade sound suppression */
    ghost_hg_pin_cs_idx   = -1;
    ghost_hg_throw_cs_idx = -1;
    for (int i = 0; i < cl.csr.max_sounds; i++) {
        const char *cs = cl.configstrings[cl.csr.sounds + i];
        if (!cs[0]) continue;
        if (!Q_stricmp(cs, "weapons/hgrena1b.wav"))
            ghost_hg_pin_cs_idx = i;
        else if (!Q_stricmp(cs, "weapons/hgrent1a.wav"))
            ghost_hg_throw_cs_idx = i;
    }
}

void Ghost_OnFireCmd(bool just_pressed, bool attacking)
{
    if (cls.state != ca_active || cls.demo.playback)
        return;

    /* Beta 8 scope: suppress ONLY physically blocked server phases. Normal
     * admission/cadence/flight/impact/MZ behavior below stays at the accepted
     * pre-Beta8 implementation. No ACK policy or weapon-readiness redesign. */
    ghost_fire_block_t block = ghost_fire_block_reason_();
    bool was_blocked = ghost_fire_was_blocked;
    if (block != GHOST_FIRE_ALLOWED) {
        if (!was_blocked) {
            Ghost_RuntimeReset("OpenTDM blocked phase");
            ghost_pred_ammo_usage = 0;
            ghost_pred_ammo_valid = false;
            ghost_last_fire_time = 0;
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("GHOST.fire_gate: blocked (%s)\n", ghost_fire_block_name_(block));
        }
        ghost_fire_was_blocked = true;
        ghost_fire_resume_pending = attacking;
        prev_attacking = attacking;
        return;
    }
    if (was_blocked && cl_predict_debug && cl_predict_debug->integer >= 2)
        Com_Printf("GHOST.fire_gate: allowed; held attack=%d\n", attacking);
    ghost_fire_was_blocked = false;
    bool rising_edge = attacking && (!prev_attacking || ghost_fire_resume_pending);
    prev_attacking = attacking;

    /* Hand-grenade cycle lifecycle — mandatory resets BEFORE the release
     * edge is interpreted, so a release after death or a weapon switch can
     * never throw for a transaction the server has abandoned. */
    if (hg_cycle.active) {
        if (cl.frame.ps.pmove.pm_type >= PM_DEAD)
            ghost_hg_cycle_reset_("death");
        else if (!ghost_weapon_is_hg())
            ghost_hg_cycle_reset_("weapon switch");
        else
            ghost_hg_cycle_tick_();
    }

    /* Spin-down sound + reset when button is released */
    if (!attacking) {
        ghost_fire_resume_pending = false;
        if (cg_was_firing && ghost_sfx_cg_spindown) {
            S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_AUTO,
                         ghost_sfx_cg_spindown, 1.0f, ATTN_NORM, 0, WSG_CHAINGUN);
            ghost_cg_spindown_supp_time = cls.realtime;
        }
        cg_shot_count         = 0;
        cg_was_firing         = false;
        ghost_hb_fire_phase   = HB_FIRE_FRAME_FIRST;  /* reset rotating phase */
        /* MZ suppression counters (cg/hb/mg) are intentionally NOT reset
         * here. They still hold the count of ghost shots that predicted a
         * server MZ but haven't yet seen the matching server event — e.g.
         * server is still processing queued +attack cmds after the local
         * release. Keeping the residual lets those trailing server MZs be
         * suppressed (the user already saw the ghost MZ), which was the
         * whole point of the count-based suppression in the first place.
         *
         * The counters decrement on each matching server MZ via
         * Ghost*_ShouldSuppressMZ, so they reach 0 naturally once the
         * server has caught up; any later MZ (from a new press or a
         * genuinely new server event) then correctly passes through.
         *
         * The earlier reset-on-release behavior was documented as
         * "let trailing server MZ events play after release", but that
         * is exactly the artifact the zero-ammo weapon-predict fix is
         * trying to hide: user releases attack with HUD = 0, then sees
         * another N muzzle flashes as the server finishes firing the
         * queued shots. Those N flashes were already shown by the ghost
         * and must be suppressed, not re-shown. */

        /* Stop the predicted gun animation as soon as fire is released so
         * pred frame index doesn't keep ticking past server frame and
         * render wrong (post-fire / idle) frames while server is parked. */
        ghost_pred_gunframe = 0;

        /* Hand grenade throw — the release edge belongs to the ADMITTED cycle
         * only.  A release with no active cycle (bounce after completion,
         * release that never had an admitted pin) does nothing.  A repeated
         * release inside one cycle is ignored (released is one-shot). */
        if (hg_cycle.active && !hg_cycle.released) {
            hg_cycle.released     = true;
            hg_cycle.release_time = cls.realtime;
            /* NO predicted throw (see the transaction comment above): the
             * server samples the live button at ITS gunframe 11, so only IT
             * knows whether this release throws or a re-press keeps holding.
             * The authoritative hgrent1a plays untouched and closes the
             * cycle when it arrives. */
            if (cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("GHOST.hg t=%u: cycle %d release noted\n",
                           cls.realtime, hg_cycle.serial);
        }
    }

    if (cl.frame.ps.pmove.pm_type >= PM_DEAD)
        return;

    /* Option E: weapon-switch intent tick (confirmation / rejection /
     * deferred activation). Then check if fire is blocked by pending
     * switch OR by ACTIVATE phase (gunframe <= activate_last). */
    ghost_switch_tick();
    if (ghost_switch_pending)
        return;

    /* Option E step 2: authoritative fire-eligibility gate. While the
     * weapon is in ACTIVATE phase (weapon-up animation), block fire
     * prediction and gun animation. Prevents "instant fire on weapon-up"
     * and animation jerk on switch transitions. */
    {
        ghost_weapon_class_t cur_wc = ghost_resolve_weapon(NULL);
        if (!ghost_fire_eligible(cur_wc))
            return;
    }

    /* Simulation-owned ammo reconciliation. Runs once per fire-cmd tick
     * so the effective-ammo gate below always sees current state.
     * Previously this was UI-driven (only ran from CL_GetDisplayedAmmo()
     * via the HUD or the `cl_ammo` macro), which meant the fire path
     * and the HUD could disagree — the HUD showed 0 while the gate
     * still admitted one more predicted shot because server ammo
     * hadn't decremented yet. Reconcile is idempotent and cheap. */
    ghost_ammo_reconcile();

    /* Debug: log gun model and weapon detection before any early returns.
     * Print on button press so the user can see what model name is active. */
    if (cl_predict_debug && cl_predict_debug->integer && rising_edge) {
        int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
        ghost_weapon_source_t src = GW_SRC_NONE;
        ghost_weapon_class_t  cls_resolved = ghost_resolve_weapon(&src);
        char pname[MAX_QPATH];
        resolve_class_from_player_ent_ex(pname, sizeof(pname));
        float hand = ghost_get_hand_multiplier();
        const char *hand_name =
            hand < 0 ? "left" :
            hand > 0 ? "right" : "center";
        Com_Printf("ghost_fire: ammo=%d view_gun=[%s] player_ent=[%s] -> %s "
                   "(src=%s, hand=%s, edge=press)\n",
                   cl.frame.ps.stats[STAT_AMMO],
                   gun_ci ? cl.configstrings[cl.csr.models + gun_ci] : "(none)",
                   pname[0] ? pname : "(none)",
                   ghost_class_name(cls_resolved),
                   ghost_source_name(src),
                   hand_name);
    }

    /* Blaster uses no ammo type (STAT_AMMO == 0 when blaster equipped).
     * Handle BEFORE the STAT_AMMO guard so the blaster can be predicted.
     * Server-side blaster auto-fires while attack is held — predict held cadence. */
    if (ghost_weapon_predict_enabled(cl_predict_blaster) && ghost_weapon_is_blaster()) {
        if (attacking && cls.realtime - last_blaster_spawn >= GHOST_BLASTER_INTERVAL)
            ghost_blaster_spawn();
        return;
    }

    /* Hand grenades have no muzzle-flash event, so register ownership here
     * independently of visual/audio prediction.  The context begins at pin
     * pull because the stock three-second fuse can also expire in-hand. */
    if (rising_edge && ghost_weapon_is_hg()) {
        vec3_t fire_start, fire_fwd;
        VectorCopy(cl.predicted_origin, fire_start);
        fire_start[2] += cl.frame.ps.viewoffset[2];
        AngleVectors(cl.predicted_angles, fire_fwd, NULL, NULL);
        CL_RecordLocalImpactCtx(WSG_HANDGRENADE, fire_start, fire_fwd);

        if (ghost_weapon_predict_enabled(cl_predict_hand_grenades)) {
            /* Admission belongs to the cycle owner: a rising edge while a
             * cycle is still active (armed, or released but its server
             * acknowledgements not yet consumed/expired) is raw bounce/mash
             * inside ONE server grenade transaction — never a new grenade,
             * never a new pin, never re-stamped ownership. */
            if (hg_cycle.active
                && cl_predict_debug && cl_predict_debug->integer >= 2)
                Com_Printf("GHOST.hg t=%u: press ignored (cycle %d active)\n",
                           cls.realtime, hg_cycle.serial);
            if (!hg_cycle.active && !ghost_hg_can_admit_()) {
                if (cl_predict_debug && cl_predict_debug->integer >= 2)
                    Com_Printf("GHOST.hg t=%u: press ignored (server not "
                               "ready: gunframe %d, ammo %d)\n",
                               cls.realtime, cl.frame.ps.gunframe,
                               cl.frame.ps.stats[STAT_AMMO]);
            } else if (!hg_cycle.active) {
                memset(&hg_cycle, 0, sizeof(hg_cycle));
                hg_cycle.active     = true;
                hg_cycle.serial     = ++hg_cycle_serial;
                hg_cycle.admit_time = cls.realtime;
                hg_cycle.guard_deadline = cls.realtime + GHOST_HG_TXN_GUARD_MS;
                if (ghost_sfx_hg_pin) {
                    /* CHAN_WEAPON, exactly like the server's own pin: the
                     * authoritative throw cue must chop this countdown at the
                     * true throw moment, the same way it chops the server's
                     * pin when prediction is off. */
                    S_StartTaggedSound(NULL, cl.frame.clientNum + 1, CHAN_WEAPON,
                                 ghost_sfx_hg_pin, 1.0f, ATTN_NORM, 0,
                                 WSG_HANDGRENADE);
                    hg_cycle.pin_played   = true;
                    hg_cycle.pin_pending  = true;   /* owns ONE server pin */
                    hg_cycle.pin_deadline = cls.realtime + GHOST_HG_PIN_ACK_MS;
                }
                if (cl_predict_debug && cl_predict_debug->integer >= 2)
                    Com_Printf("GHOST.hg t=%u: cycle %d admitted\n",
                               cls.realtime, hg_cycle.serial);
                ghost_fire_admitted_();
            }
        }
        return;
    }

    /* Per-weapon cost-aware ammo admission replaces the old raw
     * `STAT_AMMO <= 0` guard. Each ammo-consuming branch asks
     * `ghost_can_consume_ammo(cost)` against effective ammo
     * (server - pending predicted usage) so the final allowed shot
     * is the LAST one that still fits under local effective ammo —
     * no extra predicted tick after the displayed ammo has reached
     * zero locally. `cost` matches what `ghost_note_ammo_usage()`
     * will record after a successful spawn. */

    vec3_t forward, right, up;
    AngleVectors(cl.predicted_angles, forward, right, up);

    /* --- Chaingun: fires on every interval while held (not just rising edge).
     * Cost is variable per tick (1/2/3 bullets — see ghost_cg_next_tick_cost
     * which mirrors ghost_cg_shot_count_for_tick evaluated at the speculative
     * post-increment count). */
    if (ghost_weapon_predict_enabled(cl_predict_chaingun) && ghost_weapon_is_cg()) {
        if (attacking && cls.realtime - last_cg_spawn >= GHOST_CG_INTERVAL) {
            int cost = ghost_cg_next_tick_cost();
            if (ghost_can_consume_ammo(cost))
                ghost_cg_spawn(forward, right, up);
            else
                ghost_ammo_gate_log_blocked("chaingun", cost);
        }
        return;
    }

    /* --- Machinegun: fires on every interval while held --- */
    if (ghost_weapon_predict_enabled(cl_predict_machinegun) && ghost_weapon_is_mg()) {
        if (cl_predict_debug && cl_predict_debug->integer && rising_edge) {
            int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
            Com_Printf("ghost_mg: model=[%s]\n",
                       gun_ci ? cl.configstrings[cl.csr.models + gun_ci] : "(none)");
        }
        if (attacking && cls.realtime - last_mg_spawn >= GHOST_MG_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_mg_spawn(forward, right, up);
            else
                ghost_ammo_gate_log_blocked("machinegun", 1);
        }
        return;
    }

    /* --- Hyperblaster: fires on every interval while held --- */
    if (ghost_weapon_predict_enabled(cl_predict_hyperblaster) && ghost_weapon_is_hb()) {
        if (cl_predict_debug && cl_predict_debug->integer && rising_edge) {
            int gun_ci = cl.frame.ps.gunindex & GUNINDEX_MASK;
            Com_Printf("ghost_hb: model=[%s]\n",
                       gun_ci ? cl.configstrings[cl.csr.models + gun_ci] : "(none)");
        }
        if (attacking && cls.realtime - last_hb_spawn >= GHOST_HB_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_hb_spawn();
            else
                ghost_ammo_gate_log_blocked("hyperblaster", 1);
        }
        return;
    }

    /* --- Rocket launcher (held-fire cadence: GHOST_RL_INTERVAL) --- */
    if (ghost_weapon_predict_enabled(cl_predict_rockets) && ghost_weapon_is_rl()) {
        if (attacking && cls.realtime - last_rocket_spawn >= GHOST_RL_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_rocket_spawn(forward, right, up);
            else
                ghost_ammo_gate_log_blocked("rocket", 1);
        }
        return;
    }

    /* --- Railgun (held-fire cadence: GHOST_RAIL_INTERVAL) --- */
    if (ghost_weapon_predict_enabled(cl_predict_railgun) && ghost_weapon_is_rg()) {
        if (attacking && cls.realtime - last_rail_spawn >= GHOST_RAIL_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_rail_spawn(forward, right, up);
            else
                ghost_ammo_gate_log_blocked("rail", 1);
        }
        return;
    }

    /* --- Super Shotgun (held-fire cadence: GHOST_SG_INTERVAL; cost=2 shells).
     * Check before SG — "sshotg" contains "shotg". */
    if (ghost_weapon_predict_enabled(cl_predict_super_shotgun) && ghost_weapon_is_ssg()) {
        if (attacking && cls.realtime - last_sg_spawn >= GHOST_SG_INTERVAL) {
            if (ghost_can_consume_ammo(2))
                ghost_shotgun_spawn(true, forward, right, up);
            else
                ghost_ammo_gate_log_blocked("super_shotgun", 2);
        }
        return;
    }

    /* --- Shotgun (held-fire cadence: GHOST_SG_INTERVAL; cost=1 shell) --- */
    if (ghost_weapon_predict_enabled(cl_predict_shotgun) && ghost_weapon_is_sg()) {
        if (attacking && cls.realtime - last_sg_spawn >= GHOST_SG_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_shotgun_spawn(false, forward, right, up);
            else
                ghost_ammo_gate_log_blocked("shotgun", 1);
        }
        return;
    }

    /* --- Grenade launcher (held-fire cadence: GHOST_GRENADE_INTERVAL) --- */
    if (ghost_weapon_predict_enabled(cl_predict_grenades) && ghost_weapon_is_grenade()) {
        if (attacking && cls.realtime - last_grenade_spawn >= GHOST_GRENADE_INTERVAL) {
            if (ghost_can_consume_ammo(1))
                ghost_grenade_spawn();
            else
                ghost_ammo_gate_log_blocked("grenade_launcher", 1);
        }
        return;
    }
}

/*
 * Read-only snapshot of the ghost-layer runtime state for the optional
 * LAGHAX HUD `rt:` block. Keeps ghost.c the single owner of every field
 * — screen.c never peeks at internal variables directly. Safe to call
 * every frame: pure reads, zero allocations, zero locks.
 */
bool Ghost_GetRuntimeStats(ghost_runtime_stats_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));

    /* Ammo tracker. */
    out->ammo_valid     = ghost_pred_ammo_valid;
    out->server_ammo    = ghost_pred_ammo_last_server;
    out->pending_ammo   = ghost_pred_ammo_usage;
    out->effective_ammo = ghost_get_effective_ammo();

    /* Switch gate. */
    out->switch_pending  = ghost_switch_pending;
    out->switch_deferred = ghost_switch_deferred;

    /* Predicted gun animation. */
    out->pred_gunframe    = ghost_pred_gunframe;
    out->pred_anim_active = (ghost_pred_gunframe != 0);
    out->server_gunframe  = cl.frame.ps.gunframe;

    /* Rocket ghost pool — count active / suppressing / matched. */
    for (int i = 0; i < MAX_GHOSTS; i++) {
        const ghost_t *g = &ghosts[i];
        if (g->active)              out->rocket_active++;
        if (g->suppressing)         out->rocket_suppressing++;
        if (g->handoff_entnum != 0) out->rocket_matched++;
    }

    /* Hyperblaster bolt pool + dedicated counters. */
    for (int i = 0; i < MAX_GHOST_HB_BOLTS; i++) {
        const ghost_hb_bolt_t *b = &ghost_hb_bolts[i];
        if (b->active)              out->hb_active++;
        if (b->suppressing)         out->hb_suppressing++;
        if (b->handoff_entnum != 0) out->hb_matched++;
    }
    out->hb_mz_suppress = hb_mz_suppress_count;
    out->hb_fire_phase  = ghost_hb_fire_phase;

    /* Per-weapon MZ suppress counters. */
    out->cg_mz_suppress = cg_mz_suppress_count;
    out->mg_mz_suppress = mg_mz_suppress_count;

    /* Shotgun suppress windows still open — active AND suppress not yet
     * expired. `ghost_shotgun_update()` clears `active` when the total
     * lifetime expires, but the visible "window" is whatever still
     * carries the suppress-gate decision, so we count `active`
     * entries whose suppress_done flag hasn't fired. */
    for (int i = 0; i < MAX_GHOST_SHOTGUNS; i++) {
        const ghost_shotgun_t *g = &ghost_shotguns[i];
        if (g->active && !g->suppress_done)
            out->sg_active_windows++;
    }

    return true;
}

/* Called from CL_AddEntities each render frame */
void Ghost_FrameUpdate(void)
{
    /* Part A1: detect alive↔dead edges and clear stale ghost ownership
     * so projectile predictions don't leak across death/respawn. */
    bool alive = (cls.state == ca_active &&
                  cl.frame.ps.pmove.pm_type < PM_DEAD);
    if (ghost_was_alive && !alive) {
        Ghost_RuntimeReset("death");
    } else if (!ghost_was_alive && alive) {
        Ghost_RuntimeReset("respawn");
    }
    ghost_was_alive = alive;

    Ghost_UpdatePingGate();       /* adaptive ping gate — update admission state */
    Ghost_Update();               /* rocket ghosts — advance positions, expire */
    Ghost_AddToScene();           /* rocket ghosts — add to render scene */
    ghost_hb_bolts_update();      /* HB bolts — advance, expire (beta 0.96 follow-up part 3) */
    ghost_hb_bolts_add_to_scene();/* HB bolts — render */
    ghost_rail_update();          /* rail ghosts — expire timed-out entries */
    ghost_shotgun_update();       /* shotgun ghosts — expire suppress windows */
    ghost_cg_update();            /* chaingun ghosts — expire suppress windows */
    ghost_mg_update();            /* machinegun ghosts — expire suppress windows */
    ghost_update_gun_anim();      /* predicted gun animation — advance / hand off */
}

/* ==========================================================================
 * Q2PRO-X 1.6 PCE-1 — the ONE reconciliation Interface (TZ section 5.5.1).
 *
 * Ghost stays the single owner of predicted weapon admission, handoff and
 * server-duplicate suppression.  What changed is that its accepted matchers
 * now REPORT which local shot they matched instead of only a boolean, and the
 * predicted flesh paths publish a typed provisional contact.  The Player
 * Contact layer consumes those decisions and runs no distance or time matcher
 * of its own.
 *
 * The ledger below is not a second matcher: it is the record of what the
 * accepted matchers already decided, keyed by the shot identity they assign.
 * ========================================================================== */

#define GHOST_CONTACT_LEDGER_MAX 128

typedef struct {
    bool     used;
    uint32_t shot_seq;
    uint16_t subimpact;
    weapon_sound_group_t wsg;
    vec3_t   pos;
    vec3_t   normal;
    bool     flesh;
    int      entnum;
    unsigned admit_ms;
    bool     consumed;
} ghost_contact_record_t;

static ghost_contact_record_t ghost_contact_ledger[GHOST_CONTACT_LEDGER_MAX];
static int ghost_contact_ledger_cursor;

void Ghost_ContactLedgerClear(void)
{
    memset(ghost_contact_ledger, 0, sizeof(ghost_contact_ledger));
    ghost_contact_ledger_cursor = 0;
}

static q2px_contact_weapon_t ghost_contact_weapon_(weapon_sound_group_t wsg)
{
    switch (wsg) {
    case WSG_BLASTER:         return Q2PX_CW_BLASTER;
    case WSG_SHOTGUN:         return Q2PX_CW_SHOTGUN;
    case WSG_SUPERSHOTGUN:    return Q2PX_CW_SUPERSHOTGUN;
    case WSG_MACHINEGUN:      return Q2PX_CW_MACHINEGUN;
    case WSG_CHAINGUN:        return Q2PX_CW_CHAINGUN;
    case WSG_HANDGRENADE:     return Q2PX_CW_HANDGRENADE;
    case WSG_GRENADELAUNCHER: return Q2PX_CW_GRENADELAUNCHER;
    case WSG_ROCKETLAUNCHER:  return Q2PX_CW_ROCKETLAUNCHER;
    case WSG_HYPERBLASTER:    return Q2PX_CW_HYPERBLASTER;
    case WSG_RAILGUN:         return Q2PX_CW_RAILGUN;
    case WSG_BFG:             return Q2PX_CW_BFG;
    default:                  return Q2PX_CW_GENERIC;
    }
}

static void ghost_contact_make_key_(q2px_predicted_contact_key_t *key,
                                    weapon_sound_group_t wsg,
                                    uint32_t shot_seq, uint16_t subimpact)
{
    memset(key, 0, sizeof(*key));
    key->connection_generation = CL_AVFX_Contact_ConnectionGeneration();
    key->command_number = cl.cmdNumber;
    key->shot_sequence = shot_seq;
    key->subimpact = subimpact;
    key->weapon_group = (uint8_t)ghost_contact_weapon_(wsg);
}

static void ghost_contact_admit_(weapon_sound_group_t wsg, uint32_t shot_seq,
                                 uint16_t subimpact, const vec3_t pos,
                                 const vec3_t normal, const vec3_t start,
                                 bool flesh, int entnum)
{
    ghost_contact_record_t *r;
    q2px_predicted_contact_t event;

    /* Strict zero work when the layer is off: no ledger slot, no key, no
     * publication (Hard Rule #18). */
    if (!CL_AVFX_Contact_Enabled())
        return;

    r = &ghost_contact_ledger[ghost_contact_ledger_cursor];
    ghost_contact_ledger_cursor =
        (ghost_contact_ledger_cursor + 1) % GHOST_CONTACT_LEDGER_MAX;
    memset(r, 0, sizeof(*r));
    r->used = true;
    r->shot_seq = shot_seq;
    r->subimpact = subimpact;
    r->wsg = wsg;
    VectorCopy(pos, r->pos);
    VectorCopy(normal, r->normal);
    r->flesh = flesh;
    r->entnum = entnum;
    r->admit_ms = cls.realtime;

    memset(&event, 0, sizeof(event));
    ghost_contact_make_key_(&event.key, wsg, shot_seq, subimpact);
    VectorCopy(pos, event.pos);
    VectorCopy(normal, event.dir);
    VectorCopy(start, event.start);
    event.flesh = flesh;
    event.have_actor = flesh && entnum > 0;
    event.actor_entity = entnum;
    event.actor_generation = event.have_actor
        ? CL_AVFX_Contact_EntityGeneration(entnum) : 0u;
    event.admit_ms = cls.realtime;
    CL_AVFX_Contact_NotePredicted(&event);
}

q2px_prediction_resolution_t Ghost_ReconcileContact(
    const vec3_t pos, const vec3_t dir, q2px_predicted_contact_key_t *out_key)
{
    uint32_t seq = 0;
    weapon_sound_group_t wsg = WSG_NONE;
    ghost_contact_record_t *best = NULL;
    float best_d2 = FLT_MAX;

    (void)dir;
    if (!out_key)
        return Q2PX_PREDICTION_UNMATCHED;

    /* Ask the ACCEPTED matchers, in the order the parse path already uses.
     * None of this is a new matcher: each call is the identical logic the
     * boolean suppression entry points run. */
    if (ghost_shotgun_reconcile_(pos, &seq, &wsg)) {
        /* wsg already set by the shotgun matcher */
    } else if (ghost_cg_reconcile_(pos, &seq)) {
        wsg = WSG_CHAINGUN;
    } else if (ghost_mg_reconcile_(pos, &seq)) {
        wsg = WSG_MACHINEGUN;
    } else {
        return Q2PX_PREDICTION_UNMATCHED;
    }

    /* Within THAT one shot, pick the predicted sub-impact nearest the server
     * contact.  This is a selection among one shot's own pellets, not a second
     * shot matcher. */
    for (int i = 0; i < GHOST_CONTACT_LEDGER_MAX; i++) {
        ghost_contact_record_t *r = &ghost_contact_ledger[i];
        vec3_t delta;
        float d2;
        if (!r->used || r->consumed || r->shot_seq != seq)
            continue;
        VectorSubtract(r->pos, pos, delta);
        d2 = DotProduct(delta, delta);
        if (d2 < best_d2) {
            best_d2 = d2;
            best = r;
        }
    }

    if (best && best->flesh) {
        ghost_contact_make_key_(out_key, best->wsg, best->shot_seq,
                                best->subimpact);
        best->consumed = true;      /* consumed exactly ONCE */
        return Q2PX_PREDICTION_MATCHED_PREDICTED;
    }

    /* The accepted matcher owns this shot, but nothing predicted a FLESH
     * contact for it (the pellet predicted a wall, or prediction is off for
     * this family).  The server-confirmed path is complete on its own. */
    ghost_contact_make_key_(out_key, wsg, seq, 0xFFFFu);
    return Q2PX_PREDICTION_MATCHED_SERVER_ONLY;
}
