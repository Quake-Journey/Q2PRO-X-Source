/*
 * Q2PRO-X Weapon Parts Visibility — visual-only policy layer.
 *
 * This module adds a single user-facing gate that sits ON TOP of the
 * existing Q2 effect stack. It does not replace or rewrite any legacy
 * cvar (cl_muzzleflashes / cl_disable_particles / cl_dlight_hacks / ...);
 * it only adds an additional "show / hide" filter per (source, component).
 *
 * It is also strictly independent from the 0.98+ weapon-predict admission
 * gate: the ammo-aware admission gate still decides whether predicted fire
 * proceeds; WFX only decides whether the visual parts of that fire are
 * drawn. Callers must consult WFX after the existing predict/suppress
 * decision has already been made.
 *
 * Sources:
 *   OWN_PREDICTED  — local ghost/predicted visuals from ghost.c
 *   OWN_SERVER     — authoritative server effects that belong to the
 *                    local player (classified via existing ghost helpers:
 *                    Ghost_IsLocalRocketCandidate / Ghost_IsHBServerCandidate
 *                    / Ghost_*ShouldSuppress*)
 *   OTHER          — all other FX (remote players, monsters, foreign
 *                    projectiles). Used when a source cannot be
 *                    confidently classified as OWN_SERVER.
 *
 * Suppress / handoff semantics:
 *   WFX_DecideServerOwn() centralises the "predicted hidden → do not
 *   suppress server copy" rule so callers cannot get it wrong. See §9
 *   of MD/specifications/undated/tz_weapon_parts_visibility.md.
 */

#ifndef CLIENT_WEAPONFX_H
#define CLIENT_WEAPONFX_H

#include "shared/shared.h"

typedef enum {
    WFX_SRC_OWN_PREDICTED,
    WFX_SRC_OWN_SERVER,
    WFX_SRC_OTHER,
} wfx_source_t;

typedef enum {
    WFX_C_MUZZLE,               /* muzzle flash / sprite / model visual */
    WFX_C_MUZZLE_LIGHT,          /* dlight spawned by muzzle flash */
    WFX_C_HITSCAN,               /* rail beam / tracer-like direct path */
    WFX_C_PROJECTILE,            /* projectile model + inherent glow */
    WFX_C_TRAIL,                 /* projectile trail */
    WFX_C_IMPACT_WALL,           /* world/wall impact visuals */
    WFX_C_IMPACT_FLESH,          /* blood / flesh-hit visuals */
    WFX_C_EXPLOSION_VISUAL,      /* explosion sprite / model */
    WFX_C_EXPLOSION_PARTICLES,   /* explosion debris particles */
    WFX_C_EXPLOSION_LIGHT,       /* explosion dlight */
    WFX_C_HIT_MARKERS,           /* HUD hit marker */
} wfx_component_t;

typedef enum {
    WFX_SERVER_DRAW,     /* server copy should render */
    WFX_SERVER_SUPPRESS, /* predicted already drew it — skip server copy */
    WFX_SERVER_HIDE,     /* user hid own-server component entirely */
} wfx_server_decision_t;

void WFX_Init(void);

/* Master + source + component visibility check. When the master layer is
 * off the function returns true (i.e. the entire WFX layer is neutral —
 * legacy behavior). */
bool WFX_Visible(wfx_source_t src, wfx_component_t comp);

/* Decide how to treat a server-side effect that has been classified as
 * "own" (i.e. the local player's authoritative copy of a ghost-managed
 * event). Callers whose local classifier returns true should NOT raw-call
 * the existing suppress function; they should call this and branch on
 * the returned decision. */
wfx_server_decision_t WFX_DecideServerOwn(wfx_component_t comp);

/* Convenience wrapper for TE / server-entity dispatch sites. Pass the
 * result of the existing Ghost_*_ShouldSuppress (or a domain-specific
 * "is this ours" oracle) as `is_own` and the component being gated.
 * Returns true to draw, false to skip. Preserves legacy behavior when
 * the master WFX layer is off. */
bool WFX_AllowServer(bool is_own, wfx_component_t comp);

/* Three-way verdict for TE handlers that dispatch BOTH a visual and a
 * sound in the same case arm. Callers that used to skip both branches
 * on a ShouldSuppress hit can use WFX_TE_SKIP to keep legacy dedup
 * behavior, and use WFX_TE_SOUND_ONLY to honour the user's new
 * "hide visual, keep sound" intent without breaking audio. */
typedef enum {
    WFX_TE_SKIP,        /* skip visual AND sound (legacy predicted-dup dedup) */
    WFX_TE_DRAW,        /* draw visual, play sound */
    WFX_TE_SOUND_ONLY,  /* hide visual by user policy, keep sound */
} wfx_te_action_t;

wfx_te_action_t WFX_ClassifyTE(bool is_own, wfx_component_t comp);

#endif /* CLIENT_WEAPONFX_H */
