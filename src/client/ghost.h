/*
 * ghost.h — client-side ghost prediction for Q2PRO
 *
 * Covers rocket launcher and railgun.  Visual only — no effect on damage,
 * hit-registration, or any authoritative server state.
 */
#pragma once

#include "client.h"
#include "avfx_contact_core.h"

/* Call once at startup */
void Ghost_Init(void);

/* Call when connecting / disconnecting / map change */
void Ghost_Clear(void);

/* Opt-in observation only. Never changes prediction or sound suppression. */
#define ROCKET_DIAG_XYZ(v) (v)[0], (v)[1], (v)[2]
bool RocketDiag_Enabled(void);
void RocketDiag_Log(const char *event, const char *format, ...) q_printf(2, 3);
void RocketDiag_Stop(void);

/* Register models/sounds — call from CL_RegisterTEntModels() */
void Ghost_RegisterAssets(void);

/*
 * Call from CL_FinalizeCmd() when attack button state is known.
 *   just_pressed  — true on the rising edge of attack (in_attack.state & 2)
 *   attacking     — true while attack button is held (in_attack.state & 3)
 */
void Ghost_OnFireCmd(bool just_pressed, bool attacking);

/*
 * Advance rocket ghost positions, expire timed-out ghosts, expire rail ghosts.
 * Also adds rocket ghosts to the render scene.
 * Call from CL_AddEntities() — must be after CL_CalcViewValues().
 */
void Ghost_FrameUpdate(void);

/*
 * Check if a newly-arrived server EF_ROCKET entity matches a pending ghost.
 * Call from parse_entity_update() BEFORE ent->current = *state is assigned.
 */
void Ghost_TryHandoff(centity_t *cent, const centity_state_t *state);

/*
 * Returns true if the given server entity (identified by entnum + effects
 * bits + origin) should be suppressed because an active ghost already
 * covers it visually. Handles both EF_ROCKET (rocket ghost) and the
 * hyperblaster ghost bolt stream. Returns false in cl_predict_debug mode.
 */
bool Ghost_ShouldSuppress(int entnum, int effects, const vec3_t origin);

/*
 * Round 2 (architecture answer — MD/specifications/undated/tz_beta_097_hb_and_anim_followup.md):
 * classifier for "is this server entity a candidate for one of our
 * local hyperblaster ghost bolts". Used by the render-side suppress
 * gate in entities.c to decide whether to call Ghost_ShouldSuppress()
 * in addition to the EF_ROCKET fast path.
 *
 * Vanilla player HB does NOT set EF_HYPERBLASTER on every fire frame,
 * only on frames 6 and 9 per `Weapon_HyperBlaster_Fire()` in game DLL.
 * The old effect-bit gate missed the rest of our own stream, letting
 * the server bolts render alongside our ghost bolts as parallel
 * streams. This classifier catches the effectless bolts too by
 * matching projectile model + recent local burst window + spatial
 * corridor around our recent ghost spawn origins.
 *
 * Safe to call unconditionally — returns false fast when HB predict is
 * off, when cl_predict_debug is set, when we have no recent local
 * burst, or when the entity is spatially far from any of our bolts.
 */
bool Ghost_IsHBServerCandidate(const centity_state_t *state, const vec3_t origin);

/*
 * Part A2: strict classifier for local rocket ownership. Returns true
 * only when we have an active local rocket prediction AND the server
 * entity is spatially compatible with one of our ghost rockets. Used
 * by entities.c to gate rocket suppression — foreign players' rockets
 * that don't pass this classifier are never suppressed.
 *
 * Takes `entnum` so the post-handoff fast path is entity-specific:
 * paired ghosts only accept their exact paired entity, not any rocket.
 * Pre-handoff spatial matching is unchanged.
 */
bool Ghost_IsLocalRocketCandidate(int entnum, const vec3_t origin);

/*
 * Public helper for the local displayed ammo prediction (beta 0.96
 * alexj/proto follow-up part 2). Returns `max(0, ps.stats[STAT_AMMO] -
 * pending_predicted_usage)`. Callers: screen.c `anum` HUD item and
 * main.c `cl_ammo` macro. UI layer only — never rewrites ps.stats.
 */
int CL_GetDisplayedAmmo(void);

/*
 * Returns true if an incoming TE_ROCKET_EXPLOSION at `pos` should be
 * suppressed because a ghost explosion was already spawned there. Consumes
 * that shot once; a server-first match cancels its pending ghost explosion
 * and returns false so the authoritative effect/audio plays instead.
 * Requires both cl_predict_rockets and cl_predict_rockets_explosion to be on.
 */
bool GhostRocket_ShouldSuppressExplosion(const vec3_t pos);

/*
 * Called from CL_ParseTEnt() for TE_RAILTRAIL / TE_RAILTRAIL2.
 * Returns true if the tent should be suppressed (ghost already rendered it).
 * Reads te.pos1/te.pos2 which are already set by CL_ParseTEntPacket().
 */
bool GhostRail_ShouldSuppress(void);

/*
 * Render a rail trail ghost beam using the normal laser/particle pools.
 */
void CL_GhostRailTrail(const vec3_t start, const vec3_t end);

/*
 * Returns true if an incoming TE_SHOTGUN at te.pos1 should be suppressed
 * because a ghost pellet burst was already spawned for that shot.
 * Requires cl_predict_shotgun or cl_predict_super_shotgun to be on.
 */
bool GhostShotgun_ShouldSuppress(void);

/*
 * Spawn a predicted shotgun pellet hit (particles + smoke or water splash).
 * Called from ghost.c for each pellet trace that hits BSP geometry.
 */
void CL_GhostShotgunHit(const vec3_t pos, const vec3_t normal, bool in_fluid);

/*
 * Spawn a predicted rocket explosion (model + particles + sound) at `pos`.
 * Called from Ghost_Update() when the client-side trace detects BSP impact.
 */
void CL_GhostRocketExplosion(const vec3_t pos, bool in_water);

/*
 * Returns true if the server MZ_* muzzleflash event for `entnum` should be
 * suppressed because a ghost already played the fire sound and muzzle flash.
 * Only suppresses for the local player within a ~RTT-covering window.
 */
bool Ghost_ShouldSuppressMuzzleFlash(int entnum);

/*
 * Returns the predicted gun-model frame to display while the ghost animation
 * is running (i.e. the fire animation starts before the server confirms it).
 * Fills *out_lerp with the sub-frame blend fraction [0..1].
 * Returns 0 when the ghost animation is inactive (caller should use ps->gunframe).
 */
int Ghost_GetPredictedGunFrame(float *out_lerp);

/*
 * Returns true if an incoming TE_GUNSHOT at te.pos1 should be suppressed
 * because a chaingun ghost already spawned the bullet impact at that location.
 * Requires cl_predict_chaingun to be on; always returns false in debug mode.
 */
bool GhostChaingun_ShouldSuppressGunshot(void);

/*
 * Returns true if an incoming svc_sound for chaingun spin-up or spin-down
 * (weapons/chngnu1a.wav / weapons/chngnd1a.wav) should be suppressed because
 * the ghost already played it.  Call from parse.c svc_sound handler.
 */
bool GhostChaingun_SuppressSpinSound(int entity, int channel, int sound_index);

/*
 * Count-based MZ suppression for chaingun: suppress exactly as many server
 * MZ_CHAINGUN1/2/3 events as ghost ticks were fired this burst.
 * Call from effects.c CL_MuzzleFlash() instead of Ghost_ShouldSuppressMuzzleFlash
 * when mz.weapon is MZ_CHAINGUN1/2/3.
 */
bool GhostChaingun_ShouldSuppressMZ(int entnum);

/*
 * Count-based MZ suppression for hyperblaster: suppress exactly as many server
 * MZ_HYPERBLASTER events as ghost ticks fired this burst.
 * Call from effects.c CL_MuzzleFlash() for MZ_HYPERBLASTER.
 */
bool GhostHyperblaster_ShouldSuppressMZ(int entnum);

/*
 * Count-based MZ suppression for machinegun.
 * Call from effects.c CL_MuzzleFlash() for MZ_MACHINEGUN.
 */
bool GhostMG_ShouldSuppressMZ(int entnum);

/*
 * Returns true if an incoming TE_GUNSHOT should be suppressed because a
 * machinegun ghost already spawned the bullet impact at that location.
 */
bool GhostMG_ShouldSuppressGunshot(void);

/*
 * Returns true if an incoming svc_sound for hand grenade pin pull
 * (weapons/hgrena1b.wav) or throw (weapons/hgrent1a.wav) on CHAN_VOICE for the
 * local player should be suppressed because the ghost already played it.
 * Call from parse.c svc_sound handler.
 */
bool GhostHG_SuppressSound(int entity, int channel, int sound_index);

/*
 * AlexJ review 1 Part 1: record a weapon-switch intent so the ghost
 * predictor blocks fire prediction during the switch window.
 *
 * item_name: the item name from "use <name>", or NULL for weapnext/
 *            weapprev (target unknown). If item_name does not match
 *            a known weapon, the function is a no-op — so non-weapon
 *            "use" commands don't accidentally dead-stop prediction.
 *
 * Called from client-side wrappers for `use`, `weapnext`, `weapprev`
 * in main.c before forwarding the command to the server.
 */
void Ghost_OnWeaponSwitchIntent(const char *item_name);

/*
 * AlexJ review 1 Part 3: predicted HB bolt wall impact (particles +
 * explosion glow + sound). Called from ghost.c when the bolt reaches
 * its BSP hit point.
 */
void CL_GhostHBImpact(const vec3_t pos, const vec3_t normal);

/*
 * AlexJ review 1 Part 3: returns true if an incoming TE_BLASTER or
 * TE_BLASTER2 at `pos` should be suppressed because a ghost HB impact
 * was already spawned nearby. Called from CL_ParseTEnt().
 */
bool GhostHB_ShouldSuppressImpact(const vec3_t pos);

/* Exported so tent.c can read cl_predict_debug without going through ghost.c */
extern cvar_t *cl_predict_debug;

/*
 * Adaptive ping gate for weapon-predict admission.
 * Returns true when new weapon-predict admissions are allowed:
 *   — always true when cl_predict_ping_min_ms <= 0 (legacy / disabled mode)
 *   — true after ping has stayed >= cl_predict_ping_min_ms for the dwell period
 *   — false after ping has stayed <  cl_predict_ping_min_ms for the dwell period
 *   — always false when cl_predict_weapons_enable = 0
 * screen.c uses this to show/hide weapon-predict tokens in the laghax HUD.
 */
bool Ghost_WeaponPredictGateOpen(void);

/*
 * Pure ping-gate state independent of the weapon master switch.
 * predict_player.c uses this so player predict follows the same adaptive
 * ping threshold + dwell as weapon predicts, but is not silenced when
 * cl_predict_weapons_enable = 0.
 */
bool Ghost_PingGateBaseOpen(void);

/*
 * Richer runtime snapshot for the LAGHAX HUD predict-row telemetry.
 * Allows screen.c to render all required states — missing ping, opening
 * countdown, closing countdown, gate open — without duplicating gate logic.
 *
 * Two gate fields are exposed:
 *   gate_open      = master && base — governs weapon-predict admissions
 *   gate_base_open = pure ping gate — governs player-predict admission
 */
typedef struct {
    bool     master_enabled;         /* cl_predict_weapons_enable != 0          */
    bool     adaptive_enabled;       /* cl_predict_ping_min_ms > 0              */
    bool     gate_open;              /* master && base — weapons only           */
    bool     gate_base_open;         /* pure ping gate — player predict         */
    int      ping_ms;                /* cls.measure.ping at snapshot time       */
    int      min_ping_ms;            /* cl_predict_ping_min_ms->integer         */
    int      missing_ping_ms;        /* max(0, min_ping_ms - ping_ms)           */
    unsigned dwell_ms;               /* cl_predict_ping_dwell_sec * 1000        */
    unsigned remaining_ms;           /* ms remaining in current candidate       */
    bool     opening_pending;        /* base gate CLOSED, dwell toward open     */
    bool     closing_pending;        /* base gate OPEN, dwell toward close      */
    bool     any_raw_weapon_enabled; /* any cl_predict_* weapon cvar != 0       */
} ghost_ping_gate_status_t;

void Ghost_GetPingGateStatus(ghost_ping_gate_status_t *out);

/*
 * Runtime snapshot for the optional LAGHAX HUD `rt:` diagnostic block
 * (`cl_laghax_hud_show_predict_runtime`). Read-only view into the
 * internal bookkeeping of the weapon-predict / ghost layer — exposes
 * live counters and flags so advanced users can see what the predictor
 * is actually doing. This is a diagnostic helper, NOT an adaptive hook:
 * the caller must not write back, and ghost.c remains the source of
 * truth for every value.
 *
 * All counters are point-in-time reads (last call to Ghost_FrameUpdate
 * or the most recent handoff/suppress gate decision). Fields that aren't
 * applicable to the current weapon or game state are zero.
 */
typedef struct {
    /* Ammo admission tracker. Valid when ghost_pred_ammo_valid == true
     * (i.e. at least one reconcile since Ghost_Clear). */
    int  server_ammo;          /* last seen cl.frame.ps.stats[STAT_AMMO]   */
    int  pending_ammo;         /* shots predicted but not yet confirmed    */
    int  effective_ammo;       /* max(0, server_ammo - pending_ammo)       */
    bool ammo_valid;           /* false until first reconcile              */

    /* Weapon switch gate. */
    bool switch_pending;       /* client requested a switch, server not yet */
    bool switch_deferred;      /* MG/CG switch held while +attack is down   */

    /* Predicted gun frame (ghost fire animation running ahead of server). */
    bool pred_anim_active;     /* ghost_pred_gunframe != 0                  */
    int  pred_gunframe;        /* predicted frame (0 = inactive)            */
    int  server_gunframe;      /* cl.frame.ps.gunframe at snapshot time     */

    /* Rocket launcher ghost pool (MAX_GHOSTS = 8). */
    int  rocket_active;        /* count with .active                        */
    int  rocket_suppressing;   /* count with .suppressing                   */
    int  rocket_matched;       /* count with .handoff_entnum != 0           */

    /* Hyperblaster bolt pool (MAX_GHOST_HB_BOLTS = 16) + counters. */
    int  hb_active;            /* count with .active                        */
    int  hb_suppressing;       /* count with .suppressing                   */
    int  hb_matched;           /* count with .handoff_entnum != 0           */
    int  hb_mz_suppress;       /* hb_mz_suppress_count                      */
    int  hb_fire_phase;        /* ghost_hb_fire_phase                       */

    /* Chaingun / machinegun muzzle-flash suppress counters. */
    int  cg_mz_suppress;       /* cg_mz_suppress_count                      */
    int  mg_mz_suppress;       /* mg_mz_suppress_count                      */

    /* Shotgun suppress windows still open (MAX_GHOST_SHOTGUNS = 4). */
    int  sg_active_windows;    /* count with .active && !suppress_done      */
} ghost_runtime_stats_t;

/*
 * Fill *out with a point-in-time read of every runtime stats field.
 * Returns true on success (always, unless `out` is NULL); false only
 * for a NULL pointer. Safe to call every frame from the HUD — no locks,
 * no allocations.
 */
bool Ghost_GetRuntimeStats(ghost_runtime_stats_t *out);

/*
 * Q2PRO-X 1.6 PCE-1 — the ONE reconciliation Interface (TZ section 5.5.1).
 *
 * Ghost remains the single owner of predicted weapon admission, projectile
 * handoff and server-duplicate suppression.  The accepted `Ghost*ShouldSuppress*`
 * entry points above are now thin wrappers over typed matchers that also report
 * WHICH local shot matched; this function exposes that verdict.
 *
 * Returns:
 *   UNMATCHED             no accepted matcher owns this contact
 *   MATCHED_PREDICTED     a predicted FLESH contact of this shot exists; the
 *                         key identifies it and is consumed exactly once
 *   MATCHED_SERVER_ONLY   this shot is ours, but nothing predicted a flesh
 *                         contact for it
 *
 * The Player Contact layer never runs a distance or time matcher of its own.
 */
q2px_prediction_resolution_t Ghost_ReconcileContact(
    const vec3_t pos, const vec3_t dir, q2px_predicted_contact_key_t *out_key);

/* Drop every predicted-contact ledger entry (death, respawn, map, reconnect). */
void Ghost_ContactLedgerClear(void);
