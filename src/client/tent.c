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
// cl_tent.c -- client side temporary entities

#include "client.h"
#include "trail_fx.h"
#include "common/mdfour.h"
#include "ghost.h"
#include "predict_player.h"
#include "weaponfx.h"
#include "avfx.h"
#include "avfx_contact.h"

#include <float.h>

qhandle_t   cl_sfx_ric1;
qhandle_t   cl_sfx_ric2;
qhandle_t   cl_sfx_ric3;
qhandle_t   cl_sfx_lashit;
qhandle_t   cl_sfx_spark5;
qhandle_t   cl_sfx_spark6;
qhandle_t   cl_sfx_spark7;
qhandle_t   cl_sfx_railg;
qhandle_t   cl_sfx_rockexp;
qhandle_t   cl_sfx_grenexp;
qhandle_t   cl_sfx_watrexp;

// Local recent-fire impact context for weapon-volume disambiguation.
#define MAX_LOCAL_IMPACT_CTX       16
#define LOCAL_IMPACT_WINDOW_HITSCAN     500     // ms — bullets arrive instantly
#define LOCAL_IMPACT_WINDOW_RAIL       1500     // ms — predicted rail handoff window
#define LOCAL_IMPACT_WINDOW_PROJECTILE  1500    // ms — blaster bolts need travel time
#define LOCAL_IMPACT_WINDOW_BFG        20000    // ms — a BFG ball crawls at 400 wu/s (contact layer only)
#define LOCAL_IMPACT_WINDOW_ROCKET     13000    // ms — stock 8000 wu lifetime at 650 wu/s
#define LOCAL_IMPACT_WINDOW_GRENADE     4000    // ms — stock 2.5/3.0 s grenade fuses
#define LOCAL_IMPACT_WINDOW_HANDGRENADE 5000    // ms — input->gunframe 12 + 3.2 s fuse
#define LOCAL_IMPACT_HITSCAN_DOT        0.50f
#define LOCAL_IMPACT_PROJECTILE_DOT     0.35f

typedef struct {
    bool active;
    /* The gameplay/wildlife explosion route gets one claim, while the same
     * context remains readable by Contact until EndServerMessage resolves
     * flesh events authored by that explosion. */
    bool explosive_claimed;
    weapon_sound_group_t weapon_group;
    vec3_t muzzle;
    vec3_t forward;
    unsigned spawn_time;
} local_impact_ctx_t;

static local_impact_ctx_t s_local_impacts[MAX_LOCAL_IMPACT_CTX];
static int s_local_impact_idx;

/* Separate storage, shared matcher: remote observations may not evict local
 * prediction/audio/wildlife evidence. Fixed capacity even on a busy FFA. */
#define MAX_SERVER_CONTACT_CTX 128
static local_impact_ctx_t s_server_contacts[MAX_SERVER_CONTACT_CTX];
static int s_server_contact_idx;

void CL_ClearServerContactCtx(void)
{
    memset(s_server_contacts, 0, sizeof(s_server_contacts));
    s_server_contact_idx = 0;
}

void CL_RecordServerContactCtx(weapon_sound_group_t wsg,
                              const vec3_t muzzle, const vec3_t forward)
{
    local_impact_ctx_t *ctx = &s_server_contacts[s_server_contact_idx];
    memset(ctx, 0, sizeof(*ctx));
    ctx->active = true;
    ctx->weapon_group = wsg;
    VectorCopy(muzzle, ctx->muzzle);
    VectorCopy(forward, ctx->forward);
    ctx->spawn_time = cls.realtime;
    s_server_contact_idx = (s_server_contact_idx + 1) % MAX_SERVER_CONTACT_CTX;
}

// Clear all local impact attribution state. Called from Ghost_RuntimeReset()
// on death/respawn so stale fire-context windows don't survive across lives.
void CL_ClearLocalImpactCtx(void)
{
    memset(s_local_impacts, 0, sizeof(s_local_impacts));
    s_local_impact_idx = 0;
}

// Record a local player fire event for impact disambiguation.
void CL_RecordLocalImpactCtx(weapon_sound_group_t wsg, const vec3_t muzzle, const vec3_t forward)
{
    local_impact_ctx_t *ctx = &s_local_impacts[s_local_impact_idx];
    ctx->active = true;
    ctx->explosive_claimed = false;
    ctx->weapon_group = wsg;
    VectorCopy(muzzle, ctx->muzzle);
    VectorCopy(forward, ctx->forward);
    ctx->spawn_time = cls.realtime;
    s_local_impact_idx = (s_local_impact_idx + 1) % MAX_LOCAL_IMPACT_CTX;
}

/* Refresh an already-admitted local event from an authoritative server cue.
 * Hand grenades have no MZ packet, but their local pin/throw svc_sound does
 * arrive.  Updating one identity avoids leaving duplicate contexts that could
 * later claim an unrelated explosion. */
void CL_RefreshLocalImpactCtx(weapon_sound_group_t wsg, const vec3_t muzzle,
                              const vec3_t forward)
{
    for (int i = 0; i < MAX_LOCAL_IMPACT_CTX; i++) {
        int idx = (s_local_impact_idx - 1 - i + MAX_LOCAL_IMPACT_CTX)
                % MAX_LOCAL_IMPACT_CTX;
        local_impact_ctx_t *ctx = &s_local_impacts[idx];
        if (!ctx->active || ctx->weapon_group != wsg)
            continue;
        VectorCopy(muzzle, ctx->muzzle);
        VectorCopy(forward, ctx->forward);
        ctx->spawn_time = cls.realtime;
        ctx->explosive_claimed = false;
        return;
    }
    CL_RecordLocalImpactCtx(wsg, muzzle, forward);
}

// Resolve hitscan impact (TE_GUNSHOT/TE_BULLET_SPARKS/TE_SHOTGUN).
static weapon_sound_group_t CL_ResolveHitscanImpact(const vec3_t impact_pos)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_LOCAL_IMPACT_CTX; i++) {
        int idx = (s_local_impact_idx - 1 - i + MAX_LOCAL_IMPACT_CTX) % MAX_LOCAL_IMPACT_CTX;
        local_impact_ctx_t *ctx = &s_local_impacts[idx];
        if (!ctx->active)
            continue;
        if (ctx->weapon_group != WSG_MACHINEGUN
         && ctx->weapon_group != WSG_CHAINGUN
         && ctx->weapon_group != WSG_SHOTGUN
         && ctx->weapon_group != WSG_SUPERSHOTGUN)
            continue;
        if (now - ctx->spawn_time > LOCAL_IMPACT_WINDOW_HITSCAN) {
            ctx->active = false;
            continue;
        }
        vec3_t dir;
        VectorSubtract(impact_pos, ctx->muzzle, dir);
        float len = VectorNormalize(dir);
        if (len < 1.0f)
            continue;
        if (DotProduct(ctx->forward, dir) >= LOCAL_IMPACT_HITSCAN_DOT)
            return ctx->weapon_group;
    }
    return WSG_NONE;
}

// Resolve non-explosive projectile impact (blaster/HB/BFG local shots).
static weapon_sound_group_t CL_ResolveProjectileImpact(const vec3_t impact_pos)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_LOCAL_IMPACT_CTX; i++) {
        int idx = (s_local_impact_idx - 1 - i + MAX_LOCAL_IMPACT_CTX) % MAX_LOCAL_IMPACT_CTX;
        local_impact_ctx_t *ctx = &s_local_impacts[idx];
        if (!ctx->active)
            continue;
        if (ctx->weapon_group != WSG_BLASTER
         && ctx->weapon_group != WSG_HYPERBLASTER
         && ctx->weapon_group != WSG_BFG)
            continue;
        if (now - ctx->spawn_time > LOCAL_IMPACT_WINDOW_PROJECTILE) {
            /* The shared projectile route still rejects an old BFG zap, but
             * it must not DESTROY the same shot's longer-lived Contact proof.
             * At 400 wu/s a legitimate main impact commonly arrives after
             * this 1.5 s window; EndServerMessage resolves that principal
             * crater through LOCAL_IMPACT_WINDOW_BFG. */
            if (ctx->weapon_group != WSG_BFG)
                ctx->active = false;
            /* BFG falls through to the common reject while keeping proof. */
            continue;
        }
        vec3_t dir;
        VectorSubtract(impact_pos, ctx->muzzle, dir);
        float len = VectorNormalize(dir);
        if (len < 1.0f)
            continue;
        if (DotProduct(ctx->forward, dir) >= LOCAL_IMPACT_PROJECTILE_DOT)
            return ctx->weapon_group;
    }
    return WSG_NONE;
}

weapon_sound_group_t CL_ProbeLocalProjectileImpactForFixture(
    const vec3_t impact_pos)
{
    return CL_ResolveProjectileImpact(impact_pos);
}

/* Explosive ownership cannot use the generic projectile resolver:
 * - grenade fuses outlive its 1.5 s window;
 * - hand grenades have no muzzle-flash event;
 * - grenades bounce, invalidating the muzzle-forward dot gate;
 * - an airborne grenade is encoded as TE_ROCKET_EXPLOSION.
 *
 * Score every still-plausible local explosive and consume the best match so
 * one fire context can never authorize two wildlife blasts.  Straight rockets
 * retain the direction gate; bounced grenades intentionally do not. */
static weapon_sound_group_t CL_ResolveLocalExplosiveImpact(
    const vec3_t impact_pos, bool allow_rocket, vec3_t out_start)
{
    unsigned now = cls.realtime;
    int best_idx = -1;
    float best_score = FLT_MAX;

    for (int i = 0; i < MAX_LOCAL_IMPACT_CTX; i++) {
        int idx = (s_local_impact_idx - 1 - i + MAX_LOCAL_IMPACT_CTX)
                % MAX_LOCAL_IMPACT_CTX;
        local_impact_ctx_t *ctx = &s_local_impacts[idx];
        if (!ctx->active)
            continue;
        if (ctx->explosive_claimed)
            continue;

        bool grenade = ctx->weapon_group == WSG_HANDGRENADE
                    || ctx->weapon_group == WSG_GRENADELAUNCHER;
        bool rocket = ctx->weapon_group == WSG_ROCKETLAUNCHER;
        if (!grenade && (!allow_rocket || !rocket))
            continue;

        unsigned age = now - ctx->spawn_time;
        unsigned window = ctx->weapon_group == WSG_HANDGRENADE
                        ? LOCAL_IMPACT_WINDOW_HANDGRENADE
                        : grenade ? LOCAL_IMPACT_WINDOW_GRENADE
                                  : LOCAL_IMPACT_WINDOW_ROCKET;
        if (age > window) {
            ctx->active = false;
            continue;
        }

        vec3_t dir;
        VectorSubtract(impact_pos, ctx->muzzle, dir);
        float distance = VectorNormalize(dir);
        if (distance < 1.0f)
            continue;

        float score;
        if (grenade) {
            /* Stock thrown/launcher grenades are at most 800 wu/s.  Bounces
             * make direct displacement shorter, never longer; the tolerance
             * covers muzzle reconstruction and network interpolation. */
            float reachable = 800.0f * ((float)age * 0.001f) + 192.0f;
            if (distance > reachable)
                continue;
            unsigned fuse = ctx->weapon_group == WSG_HANDGRENADE ? 3000 : 2500;
            score = fabsf((float)age - (float)fuse) / (float)fuse;
        } else {
            if (DotProduct(ctx->forward, dir) < LOCAL_IMPACT_PROJECTILE_DOT)
                continue;
            /* Stock rocket speed is 650 wu/s.  Match both direction and
             * travel time, which disambiguates concurrent local projectiles. */
            float expected = 650.0f * ((float)age * 0.001f);
            score = fabsf(distance - expected) / max(distance, 192.0f);
        }

        if (score < best_score) {
            best_score = score;
            best_idx = idx;
        }
    }

    if (best_idx < 0)
        return WSG_NONE;

    local_impact_ctx_t *best = &s_local_impacts[best_idx];
    weapon_sound_group_t result = best->weapon_group;
    if (out_start)
        VectorCopy(best->muzzle, out_start);
    /* Exactly one explosive route may claim it, but Contact still needs the
     * same accepted evidence later in this outer server message to attribute
     * TE_BLOOD from a monster damaged by the grenade/rocket. */
    best->explosive_claimed = true;
    return result;
}

bool CL_ClaimLocalExplosiveImpactForFixture(weapon_sound_group_t wanted,
                                             const vec3_t impact_pos)
{
    vec3_t start;
    weapon_sound_group_t got = CL_ResolveLocalExplosiveImpact(
        impact_pos, wanted == WSG_ROCKETLAUNCHER, start);
    return got == wanted;
}

static bool CL_ResolveLocalImpactPath(const vec3_t impact_pos,
                                      weapon_sound_group_t wanted,
                                      vec3_t out_start)
{
    unsigned now = cls.realtime;
    for (int i = 0; i < MAX_LOCAL_IMPACT_CTX; i++) {
        int idx = (s_local_impact_idx - 1 - i + MAX_LOCAL_IMPACT_CTX) % MAX_LOCAL_IMPACT_CTX;
        local_impact_ctx_t *ctx = &s_local_impacts[idx];
        if (!ctx->active)
            continue;
        if (wanted != WSG_NONE && ctx->weapon_group != wanted)
            continue;
        unsigned window = wanted == WSG_RAILGUN
                        ? LOCAL_IMPACT_WINDOW_RAIL
                        : (wanted == WSG_MACHINEGUN
                        || wanted == WSG_CHAINGUN
                        || wanted == WSG_SHOTGUN
                        || wanted == WSG_SUPERSHOTGUN)
                        ? LOCAL_IMPACT_WINDOW_HITSCAN
                        : LOCAL_IMPACT_WINDOW_PROJECTILE;
        if (now - ctx->spawn_time > window) {
            /* This shared wildlife/water probe must reject a late BFG, but it
             * must not erase the same shot's longer-lived Contact ownership.
             * TE_BFG_BIGEXPLOSION queues the principal mark first and Contact
             * resolves it at EndServerMessage with LOCAL_IMPACT_WINDOW_BFG. */
            if (ctx->weapon_group != WSG_BFG)
                ctx->active = false;
            /* BFG: keep the contact proof; this route still returns false. */
            continue;
        }
        vec3_t dir;
        VectorSubtract(impact_pos, ctx->muzzle, dir);
        float len = VectorNormalize(dir);
        if (len < 1.0f)
            continue;
        float dot_gate = (window == LOCAL_IMPACT_WINDOW_HITSCAN
                       || window == LOCAL_IMPACT_WINDOW_RAIL)
                       ? LOCAL_IMPACT_HITSCAN_DOT
                       : LOCAL_IMPACT_PROJECTILE_DOT;
        if (DotProduct(ctx->forward, dir) >= dot_gate) {
            VectorCopy(ctx->muzzle, out_start);
            return true;
        }
    }
    return false;
}

/* Q2PRO-X 1.6 PCE-1 — one typed, NON-CONSUMING view of the SAME accepted fire
 * context ring the resolvers above use (TZ 2026-08-25 section 3.1: extend this
 * Interface, do not build a second weapon-attribution system).
 *
 * It reuses the identical per-family windows and dot gates; it adds no new
 * matcher, consumes no context (so `CL_ResolveLocalExplosiveImpact` still owns
 * the one-shot explosive claim) and mutates no state except expiring a context
 * that is already past its own window, exactly as the accepted resolvers do.
 *
 * Selection order: the most specific family that accepts the point, then the
 * smallest path distance, then the newest context. */
static bool CL_FindContactSourceInRing(local_impact_ctx_t *ring,
                                      int ring_count, int next,
                                      const vec3_t pos,
                                      local_contact_source_t *out,
                                      bool claim_bfg_principal,
                                      weapon_sound_group_t hint)
{
    unsigned now = cls.realtime;
    int best_idx = -1;
    int best_rank = -1;
    float best_distance = FLT_MAX;
    unsigned best_spawn = 0;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->weapon = WSG_NONE;

    for (int i = 0; i < ring_count; i++) {
        int idx = (next - 1 - i + ring_count) % ring_count;
        local_impact_ctx_t *ctx = &ring[idx];
        unsigned window;
        int rank;
        float dot_gate;
        vec3_t dir;
        float distance;
        unsigned age;

        if (!ctx->active
            || (ctx->weapon_group == WSG_BFG && ctx->explosive_claimed))
            continue;
        if (hint != WSG_NONE && ctx->weapon_group != hint
            && !(hint == WSG_MACHINEGUN && ctx->weapon_group == WSG_CHAINGUN)
            && !(hint == WSG_SHOTGUN && ctx->weapon_group == WSG_SUPERSHOTGUN)
            && !(hint == WSG_BLASTER && ctx->weapon_group == WSG_HYPERBLASTER)
            && !(hint == WSG_GRENADELAUNCHER && ctx->weapon_group == WSG_HANDGRENADE))
            continue;

        switch (ctx->weapon_group) {
        case WSG_MACHINEGUN:
        case WSG_CHAINGUN:
        case WSG_SHOTGUN:
        case WSG_SUPERSHOTGUN:
            window = LOCAL_IMPACT_WINDOW_HITSCAN;
            dot_gate = LOCAL_IMPACT_HITSCAN_DOT;
            rank = 3;
            break;
        case WSG_RAILGUN:
            window = LOCAL_IMPACT_WINDOW_RAIL;
            dot_gate = LOCAL_IMPACT_HITSCAN_DOT;
            rank = 3;
            break;
        case WSG_BLASTER:
        case WSG_HYPERBLASTER:
            window = LOCAL_IMPACT_WINDOW_PROJECTILE;
            dot_gate = LOCAL_IMPACT_PROJECTILE_DOT;
            rank = 2;
            break;
        case WSG_BFG:
            /* A BFG ball crawls at 400 wu/s and its ball keeps damaging on the
             * way, so the ordinary 1.5 s projectile window closes long before
             * the impact arrives.  This resolver is owned by the contact layer
             * alone, so widening it here changes no accepted sound, wildlife
             * or water behaviour. */
            window = LOCAL_IMPACT_WINDOW_BFG;
            dot_gate = LOCAL_IMPACT_PROJECTILE_DOT;
            rank = 2;
            break;
        case WSG_ROCKETLAUNCHER:
            window = LOCAL_IMPACT_WINDOW_ROCKET;
            dot_gate = LOCAL_IMPACT_PROJECTILE_DOT;
            rank = 2;
            break;
        case WSG_GRENADELAUNCHER:
            window = LOCAL_IMPACT_WINDOW_GRENADE;
            dot_gate = -1.0f;       /* a bounced grenade has no muzzle line */
            rank = 1;
            break;
        case WSG_HANDGRENADE:
            window = LOCAL_IMPACT_WINDOW_HANDGRENADE;
            dot_gate = -1.0f;
            rank = 1;
            break;
        default:
            continue;
        }

        age = now - ctx->spawn_time;
        if (age > window) {
            ctx->active = false;
            continue;
        }

        VectorSubtract(pos, ctx->muzzle, dir);
        distance = VectorNormalize(dir);
        if (distance < 1.0f)
            continue;

        if (dot_gate > -1.0f) {
            if (DotProduct(ctx->forward, dir) < dot_gate)
                continue;
        } else {
            /* Stock thrown / launched grenades are at most 800 wu/s.  Same
             * reachability test the accepted explosive resolver uses. */
            float reachable = 800.0f * ((float)age * 0.001f) + 192.0f;
            if (distance > reachable)
                continue;
        }

        if (rank > best_rank
            || (rank == best_rank && distance < best_distance)
            || (rank == best_rank && distance == best_distance
                && ctx->spawn_time > best_spawn)) {
            best_rank = rank;
            best_idx = idx;
            best_distance = distance;
            best_spawn = ctx->spawn_time;
        }
    }

    if (best_idx < 0)
        return false;

    {
        local_impact_ctx_t *ctx = &ring[best_idx];
        out->found = true;
        out->weapon = ctx->weapon_group;
        out->have_start = true;
        VectorCopy(ctx->muzzle, out->start);
        VectorCopy(ctx->forward, out->forward);
        out->age_ms = now - ctx->spawn_time;
        out->path_distance = best_distance;
        /* The long BFG window exists only to bridge its slow ball to the one
         * principal world mark.  Reuse the existing scoped claim bit instead
         * of deactivating the context: shared water/wildlife resolvers do not
         * read this bit and therefore retain their accepted behaviour. */
        if (claim_bfg_principal && ctx->weapon_group == WSG_BFG)
            ctx->explosive_claimed = true;
    }
    return true;
}

bool CL_ResolveLocalContactSource(const vec3_t pos, local_contact_source_t *out)
{
    return CL_FindContactSourceInRing(s_local_impacts, MAX_LOCAL_IMPACT_CTX,
                                     s_local_impact_idx, pos, out, false, WSG_NONE);
}

bool CL_ClaimLocalContactMarkSource(const vec3_t pos,
                                    local_contact_source_t *out)
{
    return CL_FindContactSourceInRing(s_local_impacts, MAX_LOCAL_IMPACT_CTX,
                                     s_local_impact_idx, pos, out, true, WSG_NONE);
}

bool CL_ResolveServerContactSource(const vec3_t pos, weapon_sound_group_t hint,
                                  local_contact_source_t *out)
{
    if (CL_FindContactSourceInRing(s_server_contacts, MAX_SERVER_CONTACT_CTX,
                                  s_server_contact_idx, pos, out, false, hint))
        return true;
    /* Quake II encodes an airborne grenade with the rocket-explosion TE.
     * A decoded grenade muzzle cue may refine that ambiguous visual family. */
    return hint == WSG_ROCKETLAUNCHER
        && CL_FindContactSourceInRing(s_server_contacts, MAX_SERVER_CONTACT_CTX,
             s_server_contact_idx, pos, out, false, WSG_GRENADELAUNCHER);
}

bool CL_ResolveLocalContactSourceForWeapon(const vec3_t pos,
    weapon_sound_group_t hint, bool claim, local_contact_source_t *out)
{
    return CL_FindContactSourceInRing(s_local_impacts, MAX_LOCAL_IMPACT_CTX,
                                     s_local_impact_idx, pos, out, claim, hint);
}

/* One local-only bridge for every instant-hit family.  Protocol temp entities
 * are shared by all players, so a recent local muzzle context is mandatory;
 * the exact rail start/end is retained once ownership is confirmed. */
static bool CL_AVFX_WildlifeHitscanImpact(weapon_sound_group_t wsg,
                                          const vec3_t event_start,
                                          const vec3_t impact_pos,
                                          const vec3_t hit_dir)
{
    switch (wsg) {
    case WSG_MACHINEGUN:
    case WSG_CHAINGUN:
    case WSG_SHOTGUN:
    case WSG_SUPERSHOTGUN:
    case WSG_RAILGUN:
        break;
    default:
        return false;
    }

    vec3_t local_start;
    if (!CL_ResolveLocalImpactPath(impact_pos, wsg, local_start))
        return false;
    const float *start = (wsg == WSG_RAILGUN && event_start)
                       ? event_start : local_start;
    CL_AVFX_WildlifeWeaponPath(wsg, start, impact_pos, hit_dir);
    return true;
}

/* One accepted local world impact -> one contact mark.
 *
 * Every mark call site funnels through here so they all prove ownership the
 * same way, with the contact layer's OWN resolver: it knows each weapon's real
 * flight time (a BFG ball is still in the air long after the shared projectile
 * window has closed) and it is not tied to whether a particular visual was
 * suppressed by prediction.  When the shot cannot be proven ours the counter
 * says so instead of the mark silently not existing. */
static void CL_Contact_MarkWorldImpact(weapon_sound_group_t wsg,
                                       const vec3_t impact_pos,
                                       const vec3_t hit_dir)
{
    CL_AVFX_Contact_NoteServerWorldImpact(wsg, impact_pos, hit_dir);
}

static void CL_AVFX_WeaponImpactAutoPath(weapon_sound_group_t wsg,
                                         const vec3_t impact_pos,
                                         const vec3_t hit_dir,
                                         bool persistent_contact)
{
    bool wildlife_done = CL_AVFX_WildlifeHitscanImpact(wsg, NULL,
                                                       impact_pos, hit_dir);
    vec3_t start;

    /* The contact layer's own ownership proof, which knows this weapon's real
     * flight time: a BFG ball is still travelling long after the shared
     * hitscan/projectile window has closed, so gating its MARK on the shared
     * resolver meant the heaviest weapon in the game never marked anything.
     * The wildlife and water routes below keep their accepted resolver
     * exactly as it was. */
    if (persistent_contact)
        CL_Contact_MarkWorldImpact(wsg, impact_pos, hit_dir);

    if (CL_ResolveLocalImpactPath(impact_pos, wsg, start)) {
        if (!wildlife_done)
            CL_AVFX_WildlifeWeaponPath(wsg, start, impact_pos, hit_dir);
        CL_AVFX_WeaponWaterImpactPath(wsg, start, impact_pos, hit_dir);
        return;
    }

    if (cls.state == ca_active && cl.frame.valid) {
        VectorCopy(cl.refdef.vieworg, start);
        /* Water impacts intentionally accept ordinary network temp entities.
         * Wildlife destruction is different: PO asked for the local player's
         * own weapon only.  Without a matched local muzzle context this may be
         * another player's impact, so it must not kill local wildlife. */
        CL_AVFX_WeaponWaterImpactPath(wsg, start, impact_pos, hit_dir);
        return;
    }

    CL_AVFX_WeaponWaterImpact(wsg, impact_pos, hit_dir);
}

void CL_DriveBFGPrincipalImpactForFixture(const vec3_t impact_pos,
                                          const vec3_t hit_dir)
{
    CL_AVFX_WeaponImpactAutoPath(WSG_BFG, impact_pos, hit_dir, true);
}

/* Preserve the existing water/puddle impact route while keeping wildlife
 * ownership strict.  Only a matched local explosive (or the exact predicted
 * own-rocket fallback) gets a radial wildlife contact. */
static void CL_AVFX_ExplosiveImpact(weapon_sound_group_t visual_wsg,
                                    weapon_sound_group_t local_wsg,
                                    const vec3_t local_start,
                                    const vec3_t impact_pos,
                                    const vec3_t hit_dir)
{
    if (local_wsg == WSG_HANDGRENADE
        || local_wsg == WSG_GRENADELAUNCHER
        || local_wsg == WSG_ROCKETLAUNCHER)
        CL_AVFX_WildlifeWeaponExplosion(local_wsg, impact_pos);

    /* A server-confirmed LOCAL explosion leaves the contact layer's scorch.
     * `local_wsg != WSG_NONE` is the accepted ownership proof this function
     * already relies on, so no new attribution is invented here. */
    if (local_wsg != WSG_NONE)
        CL_AVFX_Contact_NoteWorldImpact(local_wsg, impact_pos, hit_dir);
    else
        CL_Contact_MarkWorldImpact(visual_wsg, impact_pos, hit_dir);

    weapon_sound_group_t water_wsg = local_wsg != WSG_NONE
                                   ? local_wsg : visual_wsg;
    if (local_start) {
        CL_AVFX_WeaponWaterImpactPath(water_wsg, local_start, impact_pos,
                                      hit_dir);
    } else if (cls.state == ca_active && cl.frame.valid) {
        CL_AVFX_WeaponWaterImpactPath(water_wsg, cl.refdef.vieworg, impact_pos,
                                      hit_dir);
    } else {
        CL_AVFX_WeaponWaterImpact(water_wsg, impact_pos, hit_dir);
    }
}

qhandle_t   cl_sfx_lightning;
qhandle_t   cl_sfx_disrexp;

qhandle_t   cl_mod_explode;
qhandle_t   cl_mod_smoke;
qhandle_t   cl_mod_flash;
qhandle_t   cl_mod_parasite_segment;
qhandle_t   cl_mod_grapple_cable;
qhandle_t   cl_mod_explo4;
qhandle_t   cl_mod_bfg_explo;
qhandle_t   cl_mod_powerscreen;
qhandle_t   cl_mod_laser;
qhandle_t   cl_mod_dmspot;

qhandle_t   cl_mod_lightning;
qhandle_t   cl_mod_heatbeam;

qhandle_t   cl_mod_muzzles[MFLASH_TOTAL];

qhandle_t   cl_img_flare;

static cvar_t   *cl_muzzleflashes;
static cvar_t   *cl_bullet_impact_smoke;
static cvar_t   *cl_hit_markers;

#define MAX_FOOTSTEP_SFX    15

typedef struct {
    int         num_sfx;
    qhandle_t   sfx[MAX_FOOTSTEP_SFX];
} cl_footstep_sfx_t;

static cl_footstep_sfx_t    *cl_footstep_sfx;
static int                  cl_num_footsteps;
static qhandle_t            cl_last_footstep;

extern mtexinfo_t nulltexinfo;

/*
=================
CL_FindFootstepSurface
=================
*/
static int CL_FindFootstepSurface(int entnum)
{
    int footstep_id = FOOTSTEP_ID_DEFAULT;
    centity_t *cent = &cl_entities[entnum];

    // skip if no materials loaded
    if (cl_num_footsteps <= FOOTSTEP_RESERVED_COUNT)
        return footstep_id;

    // allow custom footsteps to be disabled
    if (cl_footsteps->integer >= 2)
        return footstep_id;

    // use an X/Y only mins/maxs copy of the entity,
    // since we don't want it to get caught inside of any geometry above or below
    const vec3_t trace_mins = { cent->mins[0], cent->mins[1], 0 };
    const vec3_t trace_maxs = { cent->maxs[0], cent->maxs[1], 0 };

    // trace start position is the entity's current origin + { 0 0 1 },
    // so that entities with their mins at 0 won't get caught in the floor
    vec3_t trace_start;
    VectorCopy(cent->current.origin, trace_start);
    trace_start[2] += 1;

    // the end of the trace starts down by half of STEPSIZE
    vec3_t trace_end;
    VectorCopy(trace_start, trace_end);
    trace_end[2] -= 9;
    if (cent->current.solid && cent->current.solid != PACKED_BSP) {
        // if the entity is a bbox'd entity, the mins.z is added to the end point as well
        trace_end[2] += cent->mins[2];
    } else {
        // otherwise use a value that should cover every monster in the game
        trace_end[2] -= 66; // should you wonder: monster_guardian is the biggest boi
    }

    // first, a trace done solely against MASK_SOLID
    trace_t tr;
    CL_Trace(&tr, trace_start, trace_end, trace_mins, trace_maxs, MASK_SOLID);

    if (tr.fraction == 1.0f) {
        // if we didn't hit anything, use default step ID
        return footstep_id;
    }

    if (tr.surface != &(nulltexinfo.c)) {
        // copy over the surfaces' step ID
        footstep_id = ((mtexinfo_t *)tr.surface)->step_id;

        // do another trace that ends instead at endpos + { 0 0 1 }, and is against MASK_SOLID | MASK_WATER
        vec3_t new_end;
        VectorCopy(tr.endpos, new_end);
        new_end[2] += 1;

        CL_Trace(&tr, trace_start, new_end, trace_mins, trace_maxs, MASK_SOLID | MASK_WATER);
        // if we hit something else, use that new footstep id instead of the first traces' value
        if (tr.surface != &(nulltexinfo.c))
            footstep_id = ((mtexinfo_t *)tr.surface)->step_id;
    }

    return footstep_id;
}

/*
=================
CL_PlayFootstepSfx
=================
*/
void CL_PlayFootstepSfx(int step_id, int entnum, float volume, float attenuation)
{
    const cl_footstep_sfx_t *sfx;
    qhandle_t footstep_sfx;
    int sfx_num;

    if (!cl_num_footsteps)
        return; // should not really happen

    if (step_id == -1)
        step_id = CL_FindFootstepSurface(entnum);

    Q_assert((unsigned)step_id < cl_num_footsteps);

    sfx = &cl_footstep_sfx[step_id];
    if (!sfx->num_sfx)
        sfx = &cl_footstep_sfx[0];
    if (!sfx->num_sfx)
        return; // no footsteps, not even fallbacks

    // pick a random footstep sound, but avoid playing the same one twice in a row
    sfx_num = Q_rand_uniform(sfx->num_sfx);
    footstep_sfx = sfx->sfx[sfx_num];
    if (footstep_sfx == cl_last_footstep)
        footstep_sfx = sfx->sfx[(sfx_num + 1) % sfx->num_sfx];

    S_StartSound(NULL, entnum, CHAN_FOOTSTEP, footstep_sfx, volume, attenuation, 0);
    cl_last_footstep = footstep_sfx;
}

/*
=================
CL_RegisterFootstep
=================
*/
static void CL_RegisterFootstep(cl_footstep_sfx_t *sfx, const char *material)
{
    char name[MAX_QPATH];
    size_t len;
    int i;

    Q_assert(!material || *material);

    for (i = 0; i < MAX_FOOTSTEP_SFX; i++) {
        if (material)
            len = Q_snprintf(name, sizeof(name), "#sound/player/steps/%s%i.wav", material, i + 1);
        else
            len = Q_snprintf(name, sizeof(name), "#sound/player/step%i.wav", i + 1);
        Q_assert(len < sizeof(name));
        if (FS_LoadFile(name + 1, NULL) < 0)
            break;
        sfx->sfx[i] = S_RegisterSound(name);
    }

    sfx->num_sfx = i;
}

/*
=================
CL_RegisterFootsteps
=================
*/
static void CL_RegisterFootsteps(void)
{
    mtexinfo_t *tex;
    int i;

    cl_last_footstep = 0;

    Z_Freep(&cl_footstep_sfx);
    if (!cl.bsp) {
        cl_num_footsteps = 0;
        return;
    }

    cl_num_footsteps = BSP_LoadMaterials(cl.bsp);
    Q_assert(cl_num_footsteps >= FOOTSTEP_RESERVED_COUNT);
    cl_footstep_sfx = Z_Malloc(sizeof(cl_footstep_sfx[0]) * cl_num_footsteps);

    for (i = 0; i < cl_num_footsteps; i++)
        cl_footstep_sfx[i].num_sfx = -1;

    // load reserved footsteps
    CL_RegisterFootstep(&cl_footstep_sfx[FOOTSTEP_ID_DEFAULT], NULL);
    CL_RegisterFootstep(&cl_footstep_sfx[FOOTSTEP_ID_LADDER], "ladder");

    // load the rest
    for (i = 0, tex = cl.bsp->texinfo; i < cl.bsp->numtexinfo; i++, tex++) {
        cl_footstep_sfx_t *sfx = &cl_footstep_sfx[tex->step_id];
        if (sfx->num_sfx == -1)
            CL_RegisterFootstep(sfx, tex->material);
    }
}

/*
=================
CL_RegisterTEntSounds
=================
*/
void CL_RegisterTEntSounds(void)
{
    cl_sfx_ric1 = S_RegisterSound("world/ric1.wav");
    cl_sfx_ric2 = S_RegisterSound("world/ric2.wav");
    cl_sfx_ric3 = S_RegisterSound("world/ric3.wav");
    cl_sfx_lashit = S_RegisterSound("weapons/lashit.wav");
    cl_sfx_spark5 = S_RegisterSound("world/spark5.wav");
    cl_sfx_spark6 = S_RegisterSound("world/spark6.wav");
    cl_sfx_spark7 = S_RegisterSound("world/spark7.wav");
    cl_sfx_railg = S_RegisterSound("weapons/railgf1a.wav");
    cl_sfx_rockexp = S_RegisterSound("weapons/rocklx1a.wav");
    cl_sfx_grenexp = S_RegisterSound("weapons/grenlx1a.wav");
    cl_sfx_watrexp = S_RegisterSound("weapons/xpld_wat.wav");

    S_RegisterSound("player/land1.wav");
    S_RegisterSound("player/fall2.wav");
    S_RegisterSound("player/fall1.wav");

    CL_RegisterFootsteps();

    cl_sfx_lightning = S_RegisterSound("weapons/tesla.wav");
    cl_sfx_disrexp = S_RegisterSound("weapons/disrupthit.wav");

    CL_HitSound_RegisterSounds();
}

static const char *const muzzlenames[MFLASH_TOTAL] = {
    [MFLASH_MACHN]     = "v_machn",
    [MFLASH_SHOTG2]    = "v_shotg2",
    [MFLASH_SHOTG]     = "v_shotg",
    [MFLASH_ROCKET]    = "v_rocket",
    [MFLASH_RAIL]      = "v_rail",
    [MFLASH_LAUNCH]    = "v_launch",
    [MFLASH_ETF_RIFLE] = "v_etf_rifle",
    [MFLASH_DIST]      = "v_dist",
    [MFLASH_BOOMER]    = "v_boomer",
    [MFLASH_BLAST]     = "v_blast",
    [MFLASH_BFG]       = "v_bfg",
    [MFLASH_BEAMER]    = "v_beamer",
};

/*
=================
CL_RegisterTEntModels
=================
*/
void CL_RegisterTEntModels(void)
{
    void *data;
    int len;

    cl_mod_explode = R_RegisterModel("models/objects/explode/tris.md2");
    cl_mod_smoke = R_RegisterModel("models/objects/smoke/tris.md2");
    cl_mod_flash = R_RegisterModel("models/objects/flash/tris.md2");
    cl_mod_parasite_segment = R_RegisterModel("models/monsters/parasite/segment/tris.md2");
    cl_mod_grapple_cable = R_RegisterModel("models/ctf/segment/tris.md2");
    cl_mod_explo4 = R_RegisterModel("models/objects/r_explode/tris.md2");
    cl_mod_bfg_explo = R_RegisterModel("sprites/s_bfg2.sp2");
    cl_mod_powerscreen = R_RegisterModel("models/items/armor/effect/tris.md2");
    cl_mod_laser = R_RegisterModel("models/objects/laser/tris.md2");
    cl_mod_dmspot = R_RegisterModel("models/objects/dmspot/tris.md2");

    cl_mod_lightning = R_RegisterModel("models/proj/lightning/tris.md2");
    cl_mod_heatbeam = R_RegisterModel("models/proj/beam/tris.md2");

    for (int i = 0; i < MFLASH_TOTAL; i++)
        cl_mod_muzzles[i] = R_RegisterModel(va("models/weapons/%s/flash/tris.md2", muzzlenames[i]));

    cl_img_flare = R_RegisterImage("misc/flare.tga", IT_SPRITE, IF_DEFAULT_FLARE);

    // check for remaster powerscreen model (ugly!)
    len = FS_LoadFile("models/items/armor/effect/tris.md2", &data);
    cl.need_powerscreen_scale = len == 2300 && Com_BlockChecksum(data, len) == 0x19fca65b;
    FS_FreeFile(data);

    Ghost_RegisterAssets();
    PredictPlayer_RegisterSounds();
}

/*
==============================================================

EXPLOSION MANAGEMENT

==============================================================
*/

#define MAX_EXPLOSIONS  256

typedef struct {
    enum {
        ex_free,
        ex_misc,
        ex_flash,
        ex_mflash,
        ex_poly,
        ex_light
    } type;

    entity_t    ent;
    int         frames;
    float       light;
    vec3_t      lightcolor;
    float       start;
    int         baseframe;
    bool        q2px_projectile_reflect;
} explosion_t;

static explosion_t  cl_explosions[MAX_EXPLOSIONS];

static void CL_ClearExplosions(void)
{
    memset(cl_explosions, 0, sizeof(cl_explosions));
}

static explosion_t *CL_AllocExplosion(void)
{
    explosion_t *e, *oldest;
    int     i;
    int     time;

    for (i = 0, e = cl_explosions; i < MAX_EXPLOSIONS; i++, e++) {
        if (e->type == ex_free) {
            memset(e, 0, sizeof(*e));
            return e;
        }
    }
// find the oldest explosion
    time = cl.time;
    oldest = cl_explosions;

    for (i = 0, e = cl_explosions; i < MAX_EXPLOSIONS; i++, e++) {
        if (e->start < time) {
            time = e->start;
            oldest = e;
        }
    }
    memset(oldest, 0, sizeof(*oldest));
    return oldest;
}

static explosion_t *CL_PlainExplosion(void)
{
    explosion_t *ex;

    ex = CL_AllocExplosion();
    VectorCopy(te.pos1, ex->ent.origin);
    ex->type = ex_poly;
    ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT;
    ex->start = cl.prevservertime;
    ex->light = 350;
    VectorSet(ex->lightcolor, 1.0f, 0.5f, 0.5f);
    ex->ent.angles[1] = Q_rand() % 360;
    ex->ent.model = cl_mod_explo4;
    ex->baseframe = 15 * (Q_rand() & 1);
    ex->frames = 15;

    return ex;
}

static void CL_BFGExplosion(const vec3_t pos)
{
    explosion_t *ex;

    ex = CL_AllocExplosion();
    VectorCopy(pos, ex->ent.origin);
    ex->type = ex_poly;
    ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT;
    ex->start = cl.prevservertime;
    ex->light = 350;
    VectorSet(ex->lightcolor, 0.0f, 1.0f, 0.0f);
    ex->ent.model = cl_mod_bfg_explo;
    ex->ent.flags |= RF_TRANSLUCENT;
    ex->ent.alpha = 0.30f;
    ex->frames = 4;
    ex->q2px_projectile_reflect = true;
}

// Q2PRO-X beta 0.96 alexj/proto follow-up: shared core for
// CL_AddWeaponMuzzleFX (server path) and CL_AddPredictedWeaponMuzzleFX
// (ghost/predict path). Factored so the two paths cannot drift apart —
// the original predict-path implementations (inside ghost_*_spawn) used
// `cl.weapon.muzzle.time = cl.servertime` while this server path used
// the previous snapshot boundary (now `cl.prevservertime`), giving predicted flashes a noticeably
// shorter effective lifetime than server flashes under the 50 ms clamp in
// entities.c. Both paths now share the same timing and roll semantics.
static void cl_store_weapon_muzzle_fx(cl_muzzlefx_t fx, const vec3_t offset, float scale)
{
    Q_assert(fx < q_countof(cl_mod_muzzles));

    if (!cl_mod_muzzles[fx])
        return;

    cl.weapon.muzzle.model = cl_mod_muzzles[fx];
    cl.weapon.muzzle.scale = scale;
    if (fx == MFLASH_MACHN || fx == MFLASH_BEAMER)
        cl.weapon.muzzle.roll = Q_rand() % 360;
    else
        cl.weapon.muzzle.roll = 0;
    VectorCopy(offset, cl.weapon.muzzle.offset);
    cl.weapon.muzzle.time = cl.prevservertime;
}

void CL_AddWeaponMuzzleFX(cl_muzzlefx_t fx, const vec3_t offset, float scale)
{
    if (!cl_muzzleflashes->integer)
        return;
    if (mz.entity != cl.frame.clientNum + 1)
        return;
    /* Q2PRO-X weapon parts visibility — authoritative server muzzle for
     * the local player maps to OWN_SERVER. Sound was dispatched earlier
     * in the CL_MuzzleFlash switch and is not affected by this gate. */
    if (!WFX_Visible(WFX_SRC_OWN_SERVER, WFX_C_MUZZLE))
        return;

    cl_store_weapon_muzzle_fx(fx, offset, scale);
}

void CL_AddPredictedWeaponMuzzleFX(cl_muzzlefx_t fx, const vec3_t offset, float scale)
{
    if (!cl_muzzleflashes->integer)
        return;
    // No `mz.entity == local` check here: the predict path is always
    // triggered by the local client for the local view weapon. There is
    // no `mz` packet in flight at this point — mz.entity would be stale.
    /* Q2PRO-X weapon parts visibility — local predicted muzzle. */
    if (!WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_MUZZLE))
        return;

    cl_store_weapon_muzzle_fx(fx, offset, scale);
}

void CL_AddMuzzleFX(const vec3_t origin, const vec3_t angles, cl_muzzlefx_t fx, int skin, float scale)
{
    explosion_t *ex;

    if (!cl_muzzleflashes->integer)
        return;
    /* Q2PRO-X weapon parts visibility — monsters / remote muzzle = OTHER. */
    if (!WFX_Visible(WFX_SRC_OTHER, WFX_C_MUZZLE))
        return;

    Q_assert(fx < q_countof(cl_mod_muzzles));

    if (!cl_mod_muzzles[fx])
        return;

    ex = CL_AllocExplosion();
    VectorCopy(origin, ex->ent.origin);
    VectorCopy(angles, ex->ent.angles);
    ex->type = ex_mflash;
    ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_TRANSLUCENT | RF_NOSHADOW | RF_FULLBRIGHT;
    ex->ent.alpha = 1.0f;
    ex->start = cl.prevservertime;
    ex->ent.model = cl_mod_muzzles[fx];
    ex->ent.skinnum = skin;
    ex->ent.scale = scale;
    if (fx != MFLASH_BOOMER)
        ex->ent.angles[2] = Q_rand() % 360;
}

// Gun smoke is an animated model, separate from the dust particles.
// Other callers (monster muzzles and AVFX) always keep their smoke.
static void CL_SmokeFlashModels(const vec3_t origin, bool smoke)
{
    explosion_t *ex;

    if (smoke) {
        ex = CL_AllocExplosion();
        VectorCopy(origin, ex->ent.origin);
        ex->type = ex_misc;
        ex->frames = 4;
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
        ex->ent.flags = RF_TRANSLUCENT | RF_NOSHADOW;
        ex->start = cl.prevservertime;
        ex->ent.model = cl_mod_smoke;
    }

    ex = CL_AllocExplosion();
    VectorCopy(origin, ex->ent.origin);
    ex->type = ex_flash;
    ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT;
    ex->frames = 2;
    ex->start = cl.prevservertime;
    ex->ent.model = cl_mod_flash;
}

void CL_SmokeAndFlash(const vec3_t origin)
{
    CL_SmokeFlashModels(origin, true);
}

void CL_BulletImpactFlash(const vec3_t origin)
{
    CL_SmokeFlashModels(origin, !cl_bullet_impact_smoke || cl_bullet_impact_smoke->integer);
}

/* TZ #1 v3 hotfix #5b 2026-05-27 — short spark dlight at impact points.
 * Stock Q2's spark TEs (TE_GUNSHOT / TE_SPARKS / TE_BULLET_SPARKS /
 * TE_SHOTGUN / TE_SCREEN_SPARKS / TE_SHIELD_SPARKS) only emit particles,
 * no dlight, so under cl_avfx night the surrounding floor stays pitch
 * black while sparks fly visibly (PO smoke 2026-05-27 screenshot
 * `Bugs/59/2026-05-27 13_00_02-Q2PRO-X.jpg`).  Adds a 150 wu radius
 * cdlight that the engine renders for ~250 ms via the standard
 * `CL_AddDLights` path → V_AddLight → `gl_dynamic_local_*` UBO path.
 * Gated by `cl_q2prox_spark_dlight` (default 0). */
/* TZ #1 v3 hotfix 2026-05-27 — eager registration in `CL_InitTEnts`
 * below.  Lazy `Cvar_Get` on first spark would leave the flag missing
 * if the menu toggle happens before any spark TE fires, breaking
 * `Q2PROXCFG_LOCAL` save-on-exit (PO smoke 2026-05-27: "ставлю Да в
 * меню, перезапускаю — значение снова Нет"). */
static cvar_t *cl_q2prox_spark_dlight;
static void CL_Q2PROX_SparkDlight(const vec3_t pos, float r, float g, float b)
{
    if (!cl_q2prox_spark_dlight) return;
    if (cl_q2prox_spark_dlight->integer == 0)
        return;
    cdlight_t *dl = CL_AllocDlight(0);
    VectorCopy(pos, dl->origin);
    dl->radius   = 150.0f;
    dl->die      = cl.time + 250;
    dl->color[0] = r;
    dl->color[1] = g;
    dl->color[2] = b;
}

static void CL_AddExplosions(void)
{
    entity_t    *ent;
    int         i;
    explosion_t *ex;
    float       frac;
    int         f;

    for (i = 0, ex = cl_explosions; i < MAX_EXPLOSIONS; i++, ex++) {
        if (ex->type == ex_free)
            continue;

        if (ex->type == ex_mflash) {
            if (cl.time - ex->start > 50)
                ex->type = ex_free;
            else
                V_AddEntity(&ex->ent);
            continue;
        }

        frac = (cl.time - ex->start) * BASE_1_FRAMETIME;
        f = floorf(frac);

        ent = &ex->ent;

        switch (ex->type) {
        case ex_misc:
        case ex_light:
            if (f >= ex->frames - 1) {
                ex->type = ex_free;
                break;
            }
            ent->alpha = 1.0f - frac / (ex->frames - 1);
            break;
        case ex_flash:
            if (f >= 1) {
                ex->type = ex_free;
                break;
            }
            ent->alpha = 1.0f;
            break;
        case ex_poly:
            if (f >= ex->frames - 1) {
                ex->type = ex_free;
                break;
            }

            if (cl_smooth_explosions->integer) {
                ent->alpha = 1.0f - frac / (ex->frames - 1);
                ent->flags |= RF_TRANSLUCENT;
            } else {
                ent->alpha = (16.0f - (float)f) / 16.0f;
                ent->alpha = max(ent->alpha, 0.0f);
            }

            if (f < 10) {
                ent->skinnum = (f >> 1);
                if (ent->skinnum < 0)
                    ent->skinnum = 0;
            } else {
                ent->flags |= RF_TRANSLUCENT;
                if (f < 13)
                    ent->skinnum = 5;
                else
                    ent->skinnum = 6;
            }
            break;
        default:
            Q_assert(!"bad type");
        }

        if (ex->type == ex_free)
            continue;

        if (ex->light)
            V_AddLight(ent->origin, ex->light * ent->alpha,
                       ex->lightcolor[0], ex->lightcolor[1], ex->lightcolor[2]);

        if (ex->type != ex_light) {
            if (ex->q2px_projectile_reflect)
                ex->ent.flags |= RF_Q2PX_PROJECTILE;
            VectorCopy(ent->origin, ent->oldorigin);

            if (f < 0)
                f = 0;
            ent->frame = ex->baseframe + f + 1;
            ent->oldframe = ex->baseframe + f;
            ent->backlerp = 1.0f - (frac - f);

            V_AddEntity(ent);
        }
    }
}

/*
==============================================================

LASER MANAGEMENT

==============================================================
*/

#define MAX_LASERS  256

typedef struct {
    vec3_t      start;
    vec3_t      end;
    int         color;
    color_t     rgba;
    int         width;
    int         lifetime, starttime;
    bool        projectile_reflect;
} laser_t;

static laser_t  cl_lasers[MAX_LASERS];

static void CL_ClearLasers(void)
{
    memset(cl_lasers, 0, sizeof(cl_lasers));
}

static laser_t *CL_AllocLaser(void)
{
    laser_t *l;
    int i;

    for (i = 0, l = cl_lasers; i < MAX_LASERS; i++, l++) {
        if (cl.time - l->starttime >= l->lifetime) {
            memset(l, 0, sizeof(*l));
            l->starttime = cl.time;
            return l;
        }
    }

    return NULL;
}

static void CL_AddLasers(void)
{
    laser_t     *l;
    entity_t    ent;
    int         i;
    int         time;

    memset(&ent, 0, sizeof(ent));

    for (i = 0, l = cl_lasers; i < MAX_LASERS; i++, l++) {
        time = l->lifetime - (cl.time - l->starttime);
        if (time <= 0) {
            continue;
        }

        if (l->color == -1) {
            ent.rgba = l->rgba;
            ent.alpha = (float)time / (float)l->lifetime;
        } else {
            ent.alpha = 0.30f;
        }

        ent.skinnum = l->color;
        ent.flags = RF_TRANSLUCENT | RF_BEAM;
        if (l->projectile_reflect)
            ent.flags |= RF_Q2PX_PROJECTILE;
        VectorCopy(l->start, ent.origin);
        VectorCopy(l->end, ent.oldorigin);
        ent.frame = l->width;

        V_AddEntity(&ent);
    }
}

static void CL_ParseLaser(unsigned colors)
{
    laser_t *l;

    l = CL_AllocLaser();
    if (!l)
        return;

    VectorCopy(te.pos1, l->start);
    VectorCopy(te.pos2, l->end);
    l->lifetime = 100;
    l->color = (colors >> ((Q_rand() % 4) * 8)) & 0xff;
    l->width = 4;
    l->projectile_reflect = true;
}

/*
==============================================================

BEAM MANAGEMENT

==============================================================
*/

#define MAX_BEAMS   128

typedef struct {
    int         entity;
    int         dest_entity;
    qhandle_t   model;
    int         endtime;
    vec3_t      offset;
    vec3_t      start, end;
} beam_t;

static beam_t   cl_beams[MAX_BEAMS];
static beam_t   cl_playerbeams[MAX_BEAMS];

static void CL_ClearBeams(void)
{
    memset(cl_beams, 0, sizeof(cl_beams));
    memset(cl_playerbeams, 0, sizeof(cl_playerbeams));
}

static void CL_ParseBeam(qhandle_t model)
{
    beam_t  *b;
    int     i;

// override any beam with the same source AND destination entities
    for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++)
        if (b->entity == te.entity1 && b->dest_entity == te.entity2)
            goto override;

// find a free beam
    for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++) {
        if (!b->model || b->endtime < cl.time) {
override:
            b->entity = te.entity1;
            b->dest_entity = te.entity2;
            b->model = model;
            b->endtime = cl.time + 200;
            VectorCopy(te.pos1, b->start);
            VectorCopy(te.pos2, b->end);
            VectorCopy(te.offset, b->offset);
            return;
        }
    }
}

static void CL_ParsePlayerBeam(qhandle_t model)
{
    beam_t  *b;
    int     i;

// override any beam with the same entity
    for (i = 0, b = cl_playerbeams; i < MAX_BEAMS; i++, b++) {
        if (b->entity == te.entity1) {
            b->model = model;
            b->endtime = cl.time + 200;
            VectorCopy(te.pos1, b->start);
            VectorCopy(te.pos2, b->end);
            VectorCopy(te.offset, b->offset);
            return;
        }
    }

// find a free beam
    for (i = 0, b = cl_playerbeams; i < MAX_BEAMS; i++, b++) {
        if (!b->model || b->endtime < cl.time) {
            b->entity = te.entity1;
            b->model = model;
            b->endtime = cl.time + 100;     // PMM - this needs to be 100 to prevent multiple heatbeams
            VectorCopy(te.pos1, b->start);
            VectorCopy(te.pos2, b->end);
            VectorCopy(te.offset, b->offset);
            return;
        }
    }
}

void CL_DrawBeam(const vec3_t start, const vec3_t end, qhandle_t model)
{
    int         i, steps;
    vec3_t      dist, angles;
    entity_t    ent;
    float       d, len, model_length;

    // calculate pitch and yaw
    VectorSubtract(end, start, dist);
    vectoangles2(dist, angles);

    // add new entities for the beams
    d = VectorNormalize(dist);
    if (model == cl_mod_lightning) {
        model_length = 35.0f;
        d -= 20.0f; // correction so it doesn't end in middle of tesla
    } else {
        model_length = 30.0f;
    }
    steps = ceilf(d / model_length);

    memset(&ent, 0, sizeof(ent));
    ent.model = model;

    // PMM - special case for lightning model .. if the real length is shorter than the model,
    // flip it around & draw it from the end to the start.  This prevents the model from going
    // through the tesla mine (instead it goes through the target)
    if ((model == cl_mod_lightning) && (steps <= 1)) {
        VectorCopy(end, ent.origin);
        ent.flags = RF_FULLBRIGHT;
        ent.angles[0] = angles[0];
        ent.angles[1] = angles[1];
        ent.angles[2] = Com_SlowRand() % 360;
        V_AddEntity(&ent);
        return;
    }

    if (steps > 1) {
        len = (d - model_length) / (steps - 1);
        VectorScale(dist, len, dist);
    }

    if (model == cl_mod_lightning) {
        ent.flags = RF_FULLBRIGHT;
        ent.angles[0] = -angles[0];
        ent.angles[1] = angles[1] + 180.0f;
    } else {
        ent.flags = RF_NOSHADOW;
        ent.angles[0] = angles[0];
        ent.angles[1] = angles[1];
    }

    VectorCopy(start, ent.origin);
    for (i = 0; i < steps; i++) {
        ent.angles[2] = Com_SlowRand() % 360;
        V_AddEntity(&ent);
        VectorAdd(ent.origin, dist, ent.origin);
    }
}

/*
=================
CL_AddBeams
=================
*/
static void CL_AddBeams(void)
{
    int         i;
    beam_t      *b;
    vec3_t      org;

// update beams
    for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++) {
        if (!b->model || b->endtime < cl.time)
            continue;

        // if coming from the player, update the start position
        if (b->entity == cl.frame.clientNum + 1)
            VectorAdd(cl.playerEntityOrigin, b->offset, org);
        else
            VectorAdd(b->start, b->offset, org);

        CL_DrawBeam(org, b->end, b->model);
    }
}

/*
=================
CL_AddPlayerBeams

Draw player locked beams.
=================
*/
static void CL_AddPlayerBeams(void)
{
    int         i, j, steps;
    beam_t      *b;
    vec3_t      dist, org;
    float       x, y, z, d;
    entity_t    ent;
    vec3_t      angles;
    float       len;
    int         framenum;
    float       model_length;
    float       hand_multiplier;
    player_state_t  *ps, *ops;

    if (cl_gun->integer == 3)
        hand_multiplier = -1;
    else if (cl_gun->integer == 2)
        hand_multiplier = 1;
    else if (info_hand->integer == 2)
        hand_multiplier = 0;
    else if (info_hand->integer == 1)
        hand_multiplier = -1;
    else
        hand_multiplier = 1;

// update beams
    for (i = 0, b = cl_playerbeams; i < MAX_BEAMS; i++, b++) {
        if (!b->model || b->endtime < cl.time)
            continue;

        // if coming from the player, update the start position
        if (b->entity == cl.frame.clientNum + 1) {
            // set up gun position
            ps = CL_KEYPS;
            ops = CL_OLDKEYPS;

            for (j = 0; j < 3; j++)
                b->start[j] = cl.refdef.vieworg[j] + ops->gunoffset[j] +
                    CL_KEYLERPFRAC * (ps->gunoffset[j] - ops->gunoffset[j]);

            x = b->offset[0];
            y = b->offset[1];
            z = b->offset[2];

            // adjust offset for gun fov
            if (cl_gunfov->value > 0) {
                float fov_x = Cvar_ClampValue(cl_gunfov, 30, 160);
                float fov_y = V_CalcFov(fov_x, 4, 3);

                x *= tanf(cl.fov_x * (M_PIf / 360)) / tanf(fov_x * (M_PIf / 360));
                z *= tanf(cl.fov_y * (M_PIf / 360)) / tanf(fov_y * (M_PIf / 360));
            }

            VectorMA(b->start, hand_multiplier * x, cl.v_right, org);
            VectorMA(org, y, cl.v_forward, org);
            VectorMA(org, z, cl.v_up, org);
            if (hand_multiplier == 0)
                VectorMA(org, -1, cl.v_up, org);

            // calculate pitch and yaw
            VectorSubtract(b->end, org, dist);

            if (b->model != cl_mod_grapple_cable) {
                d = VectorLength(dist);
                VectorScale(cl.v_forward, d, dist);
            }

            // FIXME: use cl.refdef.viewangles?
            vectoangles2(dist, angles);

            // if it's the heatbeam, draw the particle effect
            if (b->model == cl_mod_heatbeam && !sv_paused->integer)
                CL_Heatbeam(org, dist);

            framenum = 1;
        } else {
            VectorCopy(b->start, org);

            // if it's a non-origin offset, it's a player, so use the hardcoded player offset
            if (!VectorEmpty(b->offset)) {
                vec3_t  tmp, f, r, u;

                // calculate pitch and yaw
                VectorSubtract(b->end, org, dist);
                vectoangles2(dist, angles);

                tmp[0] = -angles[0];
                tmp[1] = angles[1] + 180.0f;
                tmp[2] = 0;
                AngleVectors(tmp, f, r, u);

                VectorMA(org, -b->offset[0] + 1, r, org);
                VectorMA(org, -b->offset[1], f, org);
                VectorMA(org, -b->offset[2] - 10, u, org);
            } else if (b->model == cl_mod_heatbeam) {
                // if it's a monster, do the particle effect
                CL_MonsterPlasma_Shell(b->start);
            }

            // calculate pitch and yaw
            VectorSubtract(b->end, org, dist);
            vectoangles2(dist, angles);

            framenum = 2;
        }

        // add new entities for the beams
        d = VectorNormalize(dist);
        if (b->model == cl_mod_heatbeam) {
            model_length = 32.0f;
        } else if (b->model == cl_mod_lightning) {
            model_length = 35.0f;
            d -= 20.0f; // correction so it doesn't end in middle of tesla
        } else {
            model_length = 30.0f;
        }

        // correction for grapple cable model, which has origin in the middle
        if (b->entity == cl.frame.clientNum + 1 && b->model == cl_mod_grapple_cable && hand_multiplier) {
            VectorMA(org, model_length * 0.5f, dist, org);
            d -= model_length * 0.5f;
        }

        steps = ceilf(d / model_length);

        memset(&ent, 0, sizeof(ent));
        ent.model = b->model;

        // PMM - special case for lightning model .. if the real length is shorter than the model,
        // flip it around & draw it from the end to the start.  This prevents the model from going
        // through the tesla mine (instead it goes through the target)
        if ((b->model == cl_mod_lightning) && (steps <= 1)) {
            VectorCopy(b->end, ent.origin);
            ent.flags = RF_FULLBRIGHT;
            ent.angles[0] = angles[0];
            ent.angles[1] = angles[1];
            ent.angles[2] = Com_SlowRand() % 360;
            V_AddEntity(&ent);
            continue;
        }

        if (steps > 1) {
            len = (d - model_length) / (steps - 1);
            VectorScale(dist, len, dist);
        }

        if (b->model == cl_mod_heatbeam) {
            ent.frame = framenum;
            ent.flags = RF_FULLBRIGHT;
            ent.angles[0] = -angles[0];
            ent.angles[1] = angles[1] + 180.0f;
            ent.angles[2] = cl.time % 360;
        } else if (b->model == cl_mod_lightning) {
            ent.flags = RF_FULLBRIGHT;
            ent.angles[0] = -angles[0];
            ent.angles[1] = angles[1] + 180.0f;
        } else {
            ent.flags = RF_NOSHADOW;
            ent.angles[0] = angles[0];
            ent.angles[1] = angles[1];
        }

        VectorCopy(org, ent.origin);
        for (j = 0; j < steps; j++) {
            if (b->model != cl_mod_heatbeam)
                ent.angles[2] = Com_SlowRand() % 360;
            V_AddEntity(&ent);
            VectorAdd(ent.origin, dist, ent.origin);
        }
    }
}


/*
==============================================================

SUSTAIN MANAGEMENT

==============================================================
*/

#define MAX_SUSTAINS    32

static cl_sustain_t     cl_sustains[MAX_SUSTAINS];

static void CL_ClearSustains(void)
{
    memset(cl_sustains, 0, sizeof(cl_sustains));
}

static cl_sustain_t *CL_AllocSustain(void)
{
    cl_sustain_t    *s;
    int             i;

    for (i = 0, s = cl_sustains; i < MAX_SUSTAINS; i++, s++) {
        if (s->id == 0)
            return s;
    }

    return NULL;
}

static void CL_ProcessSustain(void)
{
    cl_sustain_t    *s;
    int             i;

    for (i = 0, s = cl_sustains; i < MAX_SUSTAINS; i++, s++) {
        if (s->id) {
            if ((s->endtime >= cl.time) && (cl.time >= s->nextthink))
                s->think(s);
            else if (s->endtime < cl.time)
                s->id = 0;
        }
    }
}

static void CL_ParseSteam(void)
{
    cl_sustain_t    *s;

    if (te.entity1 == -1) {
        CL_ParticleSteamEffect(PFAM_SERVER_STEAM, te.pos1, te.dir,
                               te.color & 0xff, te.count, te.entity2);
        return;
    }

    s = CL_AllocSustain();
    if (!s)
        return;

    s->id = te.entity1;
    s->count = te.count;
    VectorCopy(te.pos1, s->org);
    VectorCopy(te.dir, s->dir);
    s->color = te.color & 0xff;
    s->magnitude = te.entity2;
    s->endtime = cl.time + te.time;
    s->think = CL_ParticleSteamEffect2;
    s->nextthink = cl.time;
}

static void CL_ParseWidow(void)
{
    cl_sustain_t    *s;

    s = CL_AllocSustain();
    if (!s)
        return;

    s->id = te.entity1;
    VectorCopy(te.pos1, s->org);
    s->endtime = cl.time + 2100;
    s->think = CL_Widowbeamout;
    s->nextthink = cl.time;
}

static void CL_ParseNuke(void)
{
    cl_sustain_t    *s;

    s = CL_AllocSustain();
    if (!s)
        return;

    s->id = 21000;
    VectorCopy(te.pos1, s->org);
    s->endtime = cl.time + 1000;
    s->think = CL_Nukeblast;
    s->nextthink = cl.time;
}

//==============================================================

static color_t  railcore_color;
static color_t  railspiral_color;

static cvar_t *cl_railtrail_type;
static cvar_t *cl_railtrail_time;
static cvar_t *cl_railcore_color;
static cvar_t *cl_railcore_width;
static cvar_t *cl_railspiral_color;
static cvar_t *cl_railspiral_radius;

static void cl_railcore_color_changed(cvar_t *self)
{
    if (!SCR_ParseColor(self->string, &railcore_color)) {
        Com_WPrintf("Invalid value '%s' for '%s'\n", self->string, self->name);
        Cvar_Reset(self);
        railcore_color.u32 = U32_RED;
    }
}

static void cl_railspiral_color_changed(cvar_t *self)
{
    if (!SCR_ParseColor(self->string, &railspiral_color)) {
        Com_WPrintf("Invalid value '%s' for '%s'\n", self->string, self->name);
        Cvar_Reset(self);
        railspiral_color.u32 = U32_BLUE;
    }
    /* Q2PRO-X 1.6 SPRGB-1 — this cvar stays the ONE authoritative modern-rail
     * spiral colour; the family's Red/Green/Blue sliders are a second view of
     * it and are kept equal after every change on either side. */
    CL_ParticleFamily_RailSpiralLegacyChanged(&railspiral_color);
}

static cvar_t *cl_q2px_rail_debug;

static void CL_RailCore(void)
{
    laser_t *l;

    l = CL_AllocLaser();
    if (!l)
        return;

    /* TEST-ONLY ownership evidence (Codex BLOCK-4): the rail core is created
     * from the server-authoritative TE_RAILTRAIL event; a shot fired by the
     * LOCAL player starts at the local view origin.  The harness asserts one
     * row per controlled shot with a small dist_local, so a background/bot
     * beam (large dist) can never satisfy the pixel gate's pairing. */
    if (cl_q2px_rail_debug && cl_q2px_rail_debug->integer) {
        vec3_t dv;
        VectorSubtract(te.pos1, cl.refdef.vieworg, dv);
        Com_Printf("RAILDBG|start=%.0f,%.0f,%.0f|end=%.0f,%.0f,%.0f|"
                   "dist_local=%.1f|predict=%d\n",
                   te.pos1[0], te.pos1[1], te.pos1[2],
                   te.pos2[0], te.pos2[1], te.pos2[2],
                   VectorLength(dv),
                   Cvar_VariableInteger("cl_predict"));
    }

    VectorCopy(te.pos1, l->start);
    VectorCopy(te.pos2, l->end);
    l->color = -1;
    l->lifetime = cl_railtrail_time->integer;
    l->width = cl_railcore_width->integer;
    l->rgba = railcore_color;
    l->projectile_reflect = true;
}

void CL_RailSpiral(void)
{
    vec3_t      move;
    vec3_t      vec;
    float       len;
    int         j;
    cparticle_t *p;
    vec3_t      right, up;
    int         i;
    float       d, c, s;
    vec3_t      dir;

    VectorCopy(te.pos1, move);
    VectorSubtract(te.pos2, te.pos1, vec);
    len = VectorNormalize(vec);

    MakeNormalVectors(vec, right, up);

    CL_ParticleFamily_Begin(PFAM_RAIL_MODERN_SPIRAL);
    for (i = 0; i < len; i++) {
        p = CL_AllocParticle();
        if (!p)
            goto done;

        p->time = cl.time;
        VectorClear(p->accel);

        d = i * 0.1f;
        c = cosf(d);
        s = sinf(d);

        VectorScale(right, c, dir);
        VectorMA(dir, s, up, dir);

        p->alpha = 1.0f;
        p->alphavel = -1.0f / (cl_railtrail_time->value + frand() * 0.2f);
        CL_ParticleFamily_SetColorRGBA(p, railspiral_color);
        for (j = 0; j < 3; j++) {
            p->org[j] = move[j] + dir[j] * cl_railspiral_radius->value;
            p->vel[j] = dir[j] * 6;
        }

        VectorAdd(move, vec, move);
    }
done:
    CL_ParticleFamily_End();
}

static void CL_RailTrail(bool wall_allowed)
{
    if (Trail_Rail(te.pos1,te.pos2,wall_allowed)) return;
    CL_Q2PX_ProjectileParticlesBegin();
    /* Q2PRO-X compat — two-pass legacy migration floor:
     *
     * Pass 1 (TE_RAILTRAIL2 routing): when the user asks for classic rail
     * mode (cl_railtrail_type 0), always use the classic path regardless of
     * TE subtype.  Before this, TE_RAILTRAIL2 silently bypassed
     * CL_OldRailTrail() and could render nothing at all.
     *
     * Pass 2 (particle-collapse floor): CL_OldRailTrail() is particle-only.
     * Q2PRO-X/q2pro particle scaling multiplies by gl_partscale, so
     *   scale = (1 + dist*0.004) * gl_partscale * p->scale
     * collapses to zero when gl_partscale == 0.  q2pro_m uses a different
     * formula (scale = gl_partscale + dist*0.01) that keeps a visible
     * distance contribution even at partscale 0.  The result: a migrated
     * config with gl_partscale 0 still shows the classic rail family in
     * q2pro_m but sees nothing in Q2PRO-X.
     *
     * When gl_partscale <= 0, use a localized old-rail compat path whose
     * particles carry a rail-only scale floor. This keeps the classic
     * q2pro_m-style dotted spiral / core family visible without changing the
     * global particle renderer behavior for any other effect. Modern users on
     * cl_railtrail_type 1/2 are unaffected. */
    if (!cl_railtrail_type->integer) {
        static cvar_t *cv_partscale;
        if (!cv_partscale)
            cv_partscale = Cvar_FindVar("gl_partscale");
        if (cv_partscale && cv_partscale->value <= 0.0f) {
            CL_OldRailTrailCompat();
        } else {
            CL_OldRailTrail();
        }
    } else {
        if (cl_railcore_width->integer > 0) {
            CL_RailCore();
        }
        if (cl_railtrail_type->integer > 1) {
            CL_RailSpiral();
        }
    }
    CL_Q2PX_ProjectileParticlesEnd();
}

/*
 * CL_GhostRocketExplosion — spawn a predicted rocket explosion at the BSP
 * impact point detected by Ghost_Update().  Replicates TE_ROCKET_EXPLOSION
 * exactly (model, particles, sound) so it is visually identical to the real
 * server explosion.  Called from ghost.c when the client-side trace hits.
 */
void CL_GhostRocketExplosion(const vec3_t pos, bool in_water)
{
    explosion_t *ex;
    RocketDiag_Log("PREDICTED_EXPLOSION", "soundhandle=%d water=%d pos=%.3f,%.3f,%.3f",
        in_water ? cl_sfx_watrexp : cl_sfx_rockexp, in_water, ROCKET_DIAG_XYZ(pos));

    /* Q2PRO-X weapon parts visibility — predicted explosion components
     * are gated individually. Sound always fires. */
    bool vis_ok   = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_EXPLOSION_VISUAL);
    bool part_ok  = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_EXPLOSION_PARTICLES);
    bool light_ok = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_EXPLOSION_LIGHT);

    if (vis_ok || light_ok) {
        ex = CL_AllocExplosion();
        VectorCopy(pos, ex->ent.origin);
        ex->type = ex_poly;
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT;
        ex->start = cl.prevservertime;
        ex->light = 350;
        VectorSet(ex->lightcolor, 1.0f, 0.5f, 0.5f);
        ex->ent.angles[1] = Q_rand() % 360;
        ex->ent.model = cl_mod_explo4;
        ex->baseframe = 15 * (Q_rand() & 1);
        ex->frames = 15;
        ex->q2px_projectile_reflect = true;

        if (cl_dlight_hacks->integer & DLHACK_SMALLER_EXPLOSION)
            ex->light = 200;
        if (!(cl_disable_explosions->integer & NOEXP_ROCKET))
            ex->type = ex_poly;
        else
            ex->type = ex_light;

        if (!vis_ok)
            ex->type = ex_light;   /* visual off → light only */
        if (!light_ok)
            ex->light = 0;         /* light off → visual only */
    }

    if (part_ok && !(cl_disable_particles->integer & NOPART_ROCKET_EXPLOSION)) {
        if (vis_ok && !in_water && !(cl_disable_explosions->integer & NOEXP_ROCKET))
            Trail_Blast(pos);
        CL_Q2PX_ProjectileParticlesBegin();
        CL_ExplosionParticles(PFAM_EXPLOSION_ROCKET, pos);
        CL_Q2PX_ProjectileParticlesEnd();
    }

    if (in_water)
        S_StartSound(pos, 0, 0, cl_sfx_watrexp, 1, ATTN_NORM, 0);
    else
        S_StartSound(pos, 0, 0, cl_sfx_rockexp, 1, ATTN_NORM, 0);
}

/*
 * CL_GhostHBImpact — spawn a predicted hyperblaster bolt wall impact at the
 * BSP hit point detected by the ghost HB bolt lifecycle (Part 3). Mirrors
 * the TE_BLASTER path: particles + small explosion glow + impact sound.
 *
 * ghost.c owns per-bolt reconciliation for BOTH server-first and predicted-first
 * ordering; the rendering helper must not keep an independent spatial ledger.
 */

void CL_GhostHBImpact(const vec3_t pos, const vec3_t normal)
{
    /* WFX gates presentation only. ghost.c records this bolt's impact even
     * when visuals are hidden; predicted audio must not be replayed by TE. */
    bool vis_ok   = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_IMPACT_WALL);
    bool light_ok = WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_EXPLOSION_LIGHT);

    /* Particles — same as TE_BLASTER (yellow blaster variant). */
    if (vis_ok) {
        CL_Q2PX_ProjectileParticlesBegin();
        CL_BlasterParticles(pos, normal);
        CL_Q2PX_ProjectileParticlesEnd();
    }

    /* Small explosion glow — mirrors TE_BLASTER explosion entity. */
    if (vis_ok || light_ok) {
        explosion_t *ex = CL_AllocExplosion();
        VectorCopy(pos, ex->ent.origin);
        {
            vec3_t dir_angles;
            vectoangles2(normal, dir_angles);
            VectorCopy(dir_angles, ex->ent.angles);
        }
        ex->type = ex_misc;
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT | RF_TRANSLUCENT;
        ex->lightcolor[0] = 1;
        ex->lightcolor[1] = 1;
        ex->start = cl.prevservertime;
        ex->light = 150;
        ex->ent.model = cl_mod_explode;
        ex->frames = 4;
        ex->q2px_projectile_reflect = true;

        if (!vis_ok)
            ex->type = ex_light;
        if (!light_ok)
            ex->light = 0;
    }

    /* Impact sound — same sound as TE_BLASTER (cl_sfx_lashit), routed
     * through the hyperblaster weapon sound group for volume control. */
    S_StartTaggedSound(pos, 0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0, WSG_HYPERBLASTER);

}

/*
 * CL_GhostRailTrail — render a predicted rail beam using the same laser/
 * particle pools as the real trail.  Called from ghost.c immediately on fire
 * so the player sees the beam without waiting for the server round-trip.
 */
void CL_GhostRailTrail(const vec3_t start, const vec3_t end)
{
    /* Q2PRO-X weapon parts visibility — predicted hitscan beam. */
    if (!WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_HITSCAN))
        return;

    /* Temporarily set the global te positions and type so CL_RailTrail()
     * can render with the caller's coordinates. */
    vec3_t saved_pos1, saved_pos2;
    int    saved_type;
    VectorCopy(te.pos1, saved_pos1);
    VectorCopy(te.pos2, saved_pos2);
    saved_type = te.type;

    VectorCopy(start, te.pos1);
    VectorCopy(end,   te.pos2);
    te.type = TE_RAILTRAIL;

    CL_RailTrail(WFX_Visible(WFX_SRC_OWN_PREDICTED,WFX_C_IMPACT_WALL));

    VectorCopy(saved_pos1, te.pos1);
    VectorCopy(saved_pos2, te.pos2);
    te.type = saved_type;
}

/*
 * CL_GhostShotgunHit — spawn a predicted shotgun pellet impact.
 * Replicates TE_SHOTGUN for solid surfaces, or a water-colored particle
 * burst for fluid impacts.  Called from ghost.c for each pellet trace hit.
 */
void CL_GhostShotgunHit(const vec3_t pos, const vec3_t normal, bool in_fluid)
{
    /* Q2PRO-X weapon parts visibility — predicted shotgun pellet impact. */
    if (!WFX_Visible(WFX_SRC_OWN_PREDICTED, WFX_C_IMPACT_WALL))
        return;

    if (in_fluid) {
        /* The predicted counterpart of a server TE_SPLASH on water. */
        CL_ParticleEffect(PFAM_SPLASH_WATER, pos, normal, 0x74, 8);
    } else {
        CL_ParticleEffect(PFAM_GUN_PUFF, pos, normal, 0, 20);
        CL_BulletImpactFlash(pos);
    }
}

static void dirtoangles(vec3_t angles)
{
    angles[0] = RAD2DEG(acosf(te.dir[2]));
    if (te.dir[0])
        angles[1] = RAD2DEG(atan2f(te.dir[1], te.dir[0]));
    else if (te.dir[1] > 0)
        angles[1] = 90;
    else if (te.dir[1] < 0)
        angles[1] = 270;
    else
        angles[1] = 0;
}

/*
=================
CL_ParseTEnt
=================
*/
static const byte splash_color[] = {0x00, 0xe0, 0xb0, 0x50, 0xd0, 0xe0, 0xe8};

/* Q2PRO-X 1.6 SPRGB-1 — the TE_SPLASH subtype IS the semantic identity.  Two
 * of these subtypes share the palette byte 0xe0, which is exactly why the
 * family follows the subtype and never the colour. */
static const particle_color_family_t splash_family[] = {
    PFAM_SPLASH_GENERIC,
    PFAM_SPLASH_SPARKS,
    PFAM_SPLASH_WATER,
    PFAM_SPLASH_BROWN_WATER,
    PFAM_SPLASH_SLIME,
    PFAM_SPLASH_LAVA,
    PFAM_SPLASH_BLOOD,
};
_Static_assert(q_countof(splash_family) == q_countof(splash_color),
               "every TE_SPLASH subtype has exactly one family");

/* Render only the visual portion of one typed own-hit candidate.  The
 * temp-entity handler keeps AVFX and audio outside this helper, so suppressing
 * an own armor visual can never suppress water reactions or ricochet sounds. */
void CL_OwnHit_EmitVisual(const q2px_own_hit_event_t *event)
{
    if (!event)
        return;

    switch (event->visual) {
    case Q2PX_OWN_HIT_BLOOD:
        CL_ParticleEffect(PFAM_BLOOD_RED, event->pos, event->dir, 0xe8, 60);
        break;
    case Q2PX_OWN_HIT_ARMOR_SPARK:
    case Q2PX_OWN_HIT_ARMOR_BULLET_SPARK:
        CL_ParticleEffect(PFAM_ARMOR_SPARKS, event->pos, event->dir, 0xe0, 6);
        CL_Q2PROX_SparkDlight(event->pos, 1.0f, 0.75f, 0.30f);
        if (event->visual == Q2PX_OWN_HIT_ARMOR_BULLET_SPARK)
            CL_BulletImpactFlash(event->pos);
        break;
    }
}

static void CL_OwnHit_SubmitVisual(q2px_own_hit_visual_t visual,
                                   const vec3_t pos, const vec3_t dir)
{
    q2px_own_hit_event_t event;

    if (CL_OwnHit_TryDefer(visual, pos, dir))
        return;
    event.visual = visual;
    VectorCopy(pos, event.pos);
    VectorCopy(dir, event.dir);
    CL_OwnHit_EmitVisual(&event);
}

/* Q2PRO-X 1.6 PCE-1 — replay ONE unattributed flesh event as the original
 * stock visual, through the accepted own-hit filter, exactly as the ordinary
 * path would have.  The contact transaction resolves BEFORE
 * `CL_OwnHit_EndMessage`, so the filter's message is still open here and its
 * deferral / own-blood suppression behaviour is preserved unchanged. */
/* The most recent TE_BLOOD's stock-visibility verdict, recorded at parse
 * time so an end-of-message stock REPLAY honors the same gates the immediate
 * visual would have.  Message-scoped: TE parse and the replay happen inside
 * one server message on one thread. */
static bool s_contact_stock_blood_ok = true;

void CL_Contact_NoteStockBloodGate(bool ok)
{
    s_contact_stock_blood_ok = ok;
}

void CL_Contact_EmitStockBlood(const vec3_t pos, const vec3_t dir, bool gib)
{
    if (!s_contact_stock_blood_ok && !gib)
        return;
    if (gib) {
        /* TE_MOREBLOOD's stock visual is the heavier gib burst, and it never
         * entered the own-hit queue in the accepted path either. */
        /* Q2PRO-X 1.6 SPRGB-1 — this is the ORDINARY stock visual replayed
         * through the ordinary gates after the contact queue declined the
         * event, so it belongs to the STANDARD heavy-blood family, exactly
         * like the immediate path.  Contact's own blood is submitted through
         * the contact frame with the accepted Contact colours and never
         * reaches a stock producer. */
        CL_ParticleEffect(PFAM_BLOOD_HEAVY, pos, dir, 0xe8, 250);
        return;
    }
    CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_BLOOD, pos, dir);
}

void CL_ParseTEnt(void)
{
    CL_HitSound_TempEntity(te.type, te.pos1, te.pos2, te.count);
    explosion_t *ex;
    int r;

    switch (te.type) {
    case TE_BLOOD:          // bullet hitting flesh
        /* Q2PRO-X weapon parts visibility — TE_BLOOD has no reliable
         * local classifier at this level; gate by OTHER, which keeps
         * backward compat (master off => always shown) and lets users
         * hide flesh impacts at their discretion.
         *
         * Q2PRO-X own-hit refinement: likely local blood is typed and may be
         * deferred until the complete outer server message has supplied its
         * matching health evidence. Far-away blood emits immediately.
         *
         * This stays a refinement layer only — the coarse gates above
         * must still admit the effect; we only narrow further, never
         * force blood visible. */
        {
            /* Q2PRO-X 1.6 Player Contact Effects — a candidate flesh event is
             * QUEUED, never rendered here: `TE_BLOOD` can precede its
             * corroborating `TE_DAMAGE_DEALT` / `svc_frame` in the same server
             * message, so the whole transaction resolves once at the end of
             * the outer message (TZ 5.1).  An unattributed event is replayed
             * as this exact stock visual at that point.  With the layer off
             * this returns false and the ordinary path is unchanged.
             *
             * The QUEUE decision is the layer's own: it must not sit behind
             * the stock-visibility gates, or hiding stock flesh impacts in
             * the weapon-parts menu (or NOPART_BLOOD) silently kills the
             * ENHANCED blood too.  The stock visual - immediate or replayed -
             * keeps every gate it always had. */
            bool stock_ok = WFX_Visible(WFX_SRC_OTHER, WFX_C_IMPACT_FLESH)
                && !(cl_disable_particles->integer & NOPART_BLOOD);
            CL_Contact_NoteStockBloodGate(stock_ok);
            if (!CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD,
                                              te.pos1, te.dir)) {
                if (stock_ok)
                    CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_BLOOD, te.pos1,
                                           te.dir);
            }
        }
        break;

    case TE_GUNSHOT:            // bullet hitting wall
    case TE_SPARKS:
    case TE_BULLET_SPARKS:
    {
        /* Suppress server TE_GUNSHOT if chaingun or machinegun ghost already
         * rendered this hit. The WFX layer refines this: under
         * WFX master ON + predicted hidden, the server copy passes through. */
        bool is_own = (te.type == TE_GUNSHOT) &&
                      (GhostChaingun_ShouldSuppressGunshot() || GhostMG_ShouldSuppressGunshot());
        wfx_te_action_t act = WFX_ClassifyTE(is_own, WFX_C_IMPACT_WALL);

        /* Q2PRO-X 2026-05-12 (PO follow-up) — AVFX water-impact must
         * run regardless of WFX_TE_SKIP: ghost.c does not emit AVFX
         * water effects on its own, so suppressing here would lose
         * the splash/rings on OWN MG/CG hits.  Skip TE_SPARKS — it's
         * not a weapon impact (used for door sparks / shieldsparks). */
        if (te.type != TE_SPARKS) {
            weapon_sound_group_t avfx_resolve = CL_ResolveHitscanImpact(te.pos1);
            int avfx_wsg = (avfx_resolve == WSG_CHAINGUN) ? WSG_CHAINGUN : WSG_MACHINEGUN;
            CL_AVFX_WeaponImpactAutoPath(avfx_wsg, te.pos1, te.dir, true);
        }

        if (act == WFX_TE_SKIP)
            break;
        bool visual_ok = (act == WFX_TE_DRAW);

        if (visual_ok) {
            /* TE_GUNSHOT never enters the own-hit queue: it is a world
             * impact, not the ordinary-armor TE emitted by CheckArmor. */
            if (te.type == TE_GUNSHOT) {
                CL_ParticleEffect(PFAM_GUN_PUFF, te.pos1, te.dir, 0, 40);
                CL_Q2PROX_SparkDlight(te.pos1, 1.0f, 0.75f, 0.30f);
            } else if (te.type == TE_SPARKS) {
                CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_ARMOR_SPARK,
                                      te.pos1, te.dir);
            } else {
                CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_ARMOR_BULLET_SPARK,
                                      te.pos1, te.dir);
            }
        }

        if (te.type != TE_SPARKS) {
            if (visual_ok && te.type == TE_GUNSHOT)
                CL_BulletImpactFlash(te.pos1);

            /* AVFX and sound stay outside the deferred visual bundle. */
            if (!is_own) { /* predicted ricochet owns audio even when hidden */
                // impact sound — resolve local weapon group for volume control
                weapon_sound_group_t impact_wsg = CL_ResolveHitscanImpact(te.pos1);
                r = Q_rand() & 15;
                if (r == 1)
                    S_StartTaggedSound(te.pos1, 0, 0, cl_sfx_ric1, 1, ATTN_NORM, 0, impact_wsg);
                else if (r == 2)
                    S_StartTaggedSound(te.pos1, 0, 0, cl_sfx_ric2, 1, ATTN_NORM, 0, impact_wsg);
                else if (r == 3)
                    S_StartTaggedSound(te.pos1, 0, 0, cl_sfx_ric3, 1, ATTN_NORM, 0, impact_wsg);
            }
            /* AVFX water impact: moved above the WFX_TE_SKIP early
             * exit so OWN MG/CG hits still react on water/puddles. */
        }
        break;
    }

    case TE_SCREEN_SPARKS:
    case TE_SHIELD_SPARKS:
        if (te.type == TE_SCREEN_SPARKS) {
            CL_ParticleEffect(PFAM_SCREEN_SPARKS, te.pos1, te.dir, 0xd0, 40);
            /* TZ #1 v3 hotfix #5b 2026-05-27 — yellow-green screen sparks. */
            CL_Q2PROX_SparkDlight(te.pos1, 0.8f, 0.9f, 0.3f);
        } else {
            CL_ParticleEffect(PFAM_SHIELD_SPARKS, te.pos1, te.dir, 0xb0, 40);
            /* TZ #1 v3 hotfix #5b 2026-05-27 — blue shield sparks. */
            CL_Q2PROX_SparkDlight(te.pos1, 0.3f, 0.5f, 1.0f);
        }
        //FIXME : replace or remove this sound
        S_StartSound(te.pos1, 0, 257, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_SHOTGUN:            // bullet hitting wall
    {
        /* Q2PRO-X weapon parts visibility — WFX refines the existing
         * GhostShotgun dup check. Under master OFF or predicted drawn,
         * legacy dedup still applies (SKIP). TE_SHOTGUN has no sound. */
        wfx_te_action_t act = WFX_ClassifyTE(GhostShotgun_ShouldSuppress(), WFX_C_IMPACT_WALL);
        if (act == WFX_TE_DRAW) {
            CL_ParticleEffect(PFAM_GUN_PUFF, te.pos1, te.dir, 0, 20);
            CL_BulletImpactFlash(te.pos1);
            /* TZ #1 v3 hotfix #5b 2026-05-27 — orange shotgun sparks. */
            CL_Q2PROX_SparkDlight(te.pos1, 1.0f, 0.75f, 0.30f);
            /* Local muzzle attribution can distinguish Shotgun vs Super
             * Shotgun.  A suppressed TE already had every predicted pellet
             * submitted by ghost.c and must not cut a carcass twice. */
            weapon_sound_group_t shot_wsg = CL_ResolveHitscanImpact(te.pos1);
            if (shot_wsg != WSG_SUPERSHOTGUN)
                shot_wsg = WSG_SHOTGUN;
            CL_AVFX_WeaponImpactAutoPath(shot_wsg, te.pos1, te.dir, true);
        }
        /* OUTSIDE the visual gate: a suppressed own blast is still a real
         * pellet hitting a real wall, and it must leave its mark. */
        CL_Contact_MarkWorldImpact(WSG_SHOTGUN, te.pos1, te.dir);
        break;
    }

    case TE_SPLASH:         // bullet hitting water
        if (cl.csr.extended && te.color == SPLASH_ELECTRIC_N64) {
            CL_ParticleEffect(PFAM_SPLASH_ELECTRIC_N64, te.pos1, te.dir,
                              0x6c, te.count / 2);
            CL_ParticleEffect(PFAM_SPLASH_ELECTRIC_N64, te.pos1, te.dir,
                              0xb0, (te.count + 1) / 2);
            te.color = SPLASH_SPARKS;
        } else {
            particle_color_family_t splash_fam;
            if (te.color >= q_countof(splash_color)) {
                r = 0x00;
                splash_fam = PFAM_SPLASH_GENERIC;
            } else {
                r = splash_color[te.color];
                splash_fam = splash_family[te.color];
            }
            CL_ParticleEffect(splash_fam, te.pos1, te.dir, r, te.count);
        }

        if (te.color == SPLASH_SPARKS) {
            r = Q_rand() & 3;
            if (r == 0)
                S_StartSound(te.pos1, 0, 0, cl_sfx_spark5, 1, ATTN_STATIC, 0);
            else if (r == 1)
                S_StartSound(te.pos1, 0, 0, cl_sfx_spark6, 1, ATTN_STATIC, 0);
            else
                S_StartSound(te.pos1, 0, 0, cl_sfx_spark7, 1, ATTN_STATIC, 0);
        }
        /* Q2PRO-X 2026-05-12 — AVFX weapon impacts on water/puddles.
         * TE_SPLASH is "bullet hitting water"; protocol does not
         * encode the originating weapon.  Use the local hitscan
         * resolver (returns MG/CG for OWN shots), otherwise fallback
         * to WSG_MACHINEGUN for an unobtrusive default. */
        {
            weapon_sound_group_t splash_wsg = CL_ResolveHitscanImpact(te.pos1);
            int avfx_wsg;
            switch (splash_wsg) {
            case WSG_CHAINGUN:     avfx_wsg = WSG_CHAINGUN; break;
            case WSG_SHOTGUN:      avfx_wsg = WSG_SHOTGUN; break;
            case WSG_SUPERSHOTGUN: avfx_wsg = WSG_SUPERSHOTGUN; break;
            default:               avfx_wsg = WSG_MACHINEGUN; break;
            }
            CL_AVFX_WeaponWaterImpactBspWaterDirect(avfx_wsg, te.pos1, te.dir);
        }
        break;

    case TE_LASER_SPARKS:
        CL_ParticleEffect2(PFAM_SERVER_SPARKS, te.pos1, te.dir,
                           te.color, te.count);
        break;

    case TE_BLUEHYPERBLASTER:   // broken version
        CL_Q2PX_ProjectileParticlesBegin();
        CL_BlasterParticles(te.pos1, te.pos2);
        CL_Q2PX_ProjectileParticlesEnd();
        /* Q2PRO-X 2026-05-12 (PO follow-up) — Blue HB projectile
         * impact variants were missed in the first pass.  These TEs
         * are HB-specific by name, so route directly to WSG_HYPERBLASTER. */
        CL_AVFX_WeaponImpactAutoPath(WSG_HYPERBLASTER, te.pos1, NULL, true);
        /* TZ #1 v3 hotfix #6 — blue spark dlight. */
        CL_Q2PROX_SparkDlight(te.pos1, 0.3f, 0.5f, 1.0f);
        break;

    case TE_BLUEHYPERBLASTER_2: // fixed version
        CL_Q2PX_ProjectileParticlesBegin();
        CL_BlasterParticles(te.pos1, te.dir);
        CL_Q2PX_ProjectileParticlesEnd();
        CL_AVFX_WeaponImpactAutoPath(WSG_HYPERBLASTER, te.pos1, te.dir, true);
        CL_Q2PROX_SparkDlight(te.pos1, 0.3f, 0.5f, 1.0f);
        break;

    case TE_BLASTER:            // blaster hitting wall
    case TE_BLASTER2:           // green blaster hitting wall
    {
        /* Part 3: suppress duplicate server blaster impact if a ghost HB
         * bolt already spawned the impact FX at the same position. WFX
         * refines this: under predicted-hidden the server copy passes. */
        bool is_own = GhostHB_ShouldSuppressImpact(te.pos1);
        wfx_te_action_t act = WFX_ClassifyTE(is_own, WFX_C_IMPACT_WALL);

        /* Q2PRO-X 2026-05-12 (PO follow-up) — AVFX water-impact must
         * run regardless of WFX_TE_SKIP: ghost.c does not emit AVFX
         * water effects on its own, so suppressing here would lose
         * the splash/rings/steam on OWN blaster / hyperblaster hits.
         * Resolve own-shot weapon group (BLASTER vs HYPERBLASTER) and
         * fall back to WSG_BLASTER when opponent fire returns NONE. */
        {
            weapon_sound_group_t avfx_resolve = CL_ResolveProjectileImpact(te.pos1);
            int avfx_wsg = (avfx_resolve == WSG_HYPERBLASTER) ? WSG_HYPERBLASTER : WSG_BLASTER;
            CL_AVFX_WeaponImpactAutoPath(avfx_wsg, te.pos1, te.dir, true);
        }

        if (act == WFX_TE_SKIP)
            break;
        bool visual_ok = (act == WFX_TE_DRAW);

        if (visual_ok) {
            ex = CL_AllocExplosion();
            VectorCopy(te.pos1, ex->ent.origin);
            dirtoangles(ex->ent.angles);
            ex->type = ex_misc;
            ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT | RF_TRANSLUCENT;
            if (te.type == TE_BLASTER) {
                CL_Q2PX_ProjectileParticlesBegin();
                CL_BlasterParticles(te.pos1, te.dir);
                CL_Q2PX_ProjectileParticlesEnd();
                ex->lightcolor[0] = 1;
                ex->lightcolor[1] = 1;
                /* TZ #1 v3 hotfix #6 2026-05-27 — additional 250 ms spark
                 * dlight so the impact lights the surface for the entire
                 * spark lifetime (the explosion sprite dlight already
                 * fires via `ex->light`, but it fades over 3 frames and
                 * uses a single point — sparks scatter beyond that).
                 * Yellow color matches the blaster bolt. */
                CL_Q2PROX_SparkDlight(te.pos1, 1.0f, 0.9f, 0.3f);
            } else {
                CL_Q2PX_ProjectileParticlesBegin();
                CL_BlasterParticles2(PFAM_HYPERBLASTER_IMPACT, te.pos1,
                                     te.dir, 0xd0);
                CL_Q2PX_ProjectileParticlesEnd();
                ex->ent.skinnum = 1;
                ex->lightcolor[1] = 1;
                /* TZ #1 v3 hotfix #6 — green spark dlight for TE_BLASTER2. */
                CL_Q2PROX_SparkDlight(te.pos1, 0.3f, 1.0f, 0.3f);
            }
            ex->start = cl.prevservertime;
            ex->light = 150;
            ex->ent.model = cl_mod_explode;
            ex->frames = 4;
            ex->q2px_projectile_reflect = true;
        }
        {
            weapon_sound_group_t blaster_wsg = CL_ResolveProjectileImpact(te.pos1);
            if (!is_own)
                S_StartTaggedSound(te.pos1, 0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0, blaster_wsg);
            /* AVFX water impact: moved above the WFX_TE_SKIP early
             * exit so OWN blaster / hyperblaster hits still react. */
        }
        break;
    }

    case TE_FLECHETTE:          // flechette — not in base-Q2 weapon volume scope
        ex = CL_AllocExplosion();
        VectorCopy(te.pos1, ex->ent.origin);
        dirtoangles(ex->ent.angles);
        ex->type = ex_misc;
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT | RF_TRANSLUCENT;
        CL_BlasterParticles2(PFAM_FLECHETTE_IMPACT, te.pos1, te.dir, 0x6f);  // 75
        ex->ent.skinnum = 2;
        VectorSet(ex->lightcolor, 0.19f, 0.41f, 0.75f);
        ex->start = cl.prevservertime;
        ex->light = 150;
        ex->ent.model = cl_mod_explode;
        ex->frames = 4;
        S_StartSound(te.pos1, 0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_RAILTRAIL:          // railgun effect
    case TE_RAILTRAIL2:
    {
        /* Q2PRO-X weapon parts visibility — WFX layer refines the
         * GhostRail dup check. Legacy SKIP still dedups predicted-drawn
         * beams. User-hidden hitscan hides visual but keeps the audio. */
        bool is_own = GhostRail_ShouldSuppress();
        if (RocketDiag_Enabled())
            RocketDiag_Log("SERVER_RAIL", "match=%d type=%d",is_own,te.type);
        wfx_te_action_t act = WFX_ClassifyTE(is_own, WFX_C_HITSCAN);

        /* Q2PRO-X 2026-05-12 (PO follow-up) — AVFX water-impact must
         * run regardless of WFX_TE_SKIP: ghost.c does not emit AVFX
         * water effects on its own, so suppressing here would lose
         * the fountain/rings/steam on OWN rail hits.  The rail endpoint
         * te.pos2 is the impact point. */
        CL_AVFX_WildlifeHitscanImpact(WSG_RAILGUN, te.pos1, te.pos2, te.dir);
        CL_Contact_MarkWorldImpact(WSG_RAILGUN, te.pos2, te.dir);
        /* The authoritative rail ray carries both events at once. Unlike a
         * tracked projectile it has no separate water-entry entity/TE. */
        CL_AVFX_WeaponWaterEntryPath(WSG_RAILGUN, te.pos1, te.pos2, te.dir);
        CL_AVFX_WeaponWaterImpactPath(WSG_RAILGUN, te.pos1, te.pos2, te.dir);

        if (act == WFX_TE_SKIP)
            break;
        if (act == WFX_TE_DRAW)
            CL_RailTrail(WFX_AllowServer(is_own,WFX_C_IMPACT_WALL));
        if (!is_own) /* visual visibility must not replay predicted audio */
            S_StartTaggedSound(te.pos2, 0, 0, cl_sfx_railg, 1, ATTN_NORM, 0, WSG_RAILGUN);
        /* AVFX water impact: moved above the WFX_TE_SKIP early exit
         * so OWN rail hits still react on water/puddles. */
        break;
    }

    case TE_GRENADE_EXPLOSION:
    case TE_GRENADE_EXPLOSION_WATER:
    {
        /* Q2PRO-X weapon parts visibility — grenade explosion is not
         * predicted in this build, so classification is OTHER.  Each
         * component gates independently; sound always plays. */
        bool vis_ok   = WFX_Visible(WFX_SRC_OTHER, WFX_C_EXPLOSION_VISUAL);
        bool part_ok  = WFX_Visible(WFX_SRC_OTHER, WFX_C_EXPLOSION_PARTICLES);
        bool light_ok = WFX_Visible(WFX_SRC_OTHER, WFX_C_EXPLOSION_LIGHT);

        if (vis_ok || light_ok) {
            ex = CL_PlainExplosion();
            ex->q2px_projectile_reflect = true;
            ex->frames = 19;
            ex->baseframe = 30;
            if (cl_disable_explosions->integer & NOEXP_GRENADE)
                ex->type = ex_light;
            if (cl_dlight_hacks->integer & DLHACK_SMALLER_EXPLOSION)
                ex->light = 200;
            if (!vis_ok)
                ex->type = ex_light;
            if (!light_ok)
                ex->light = 0;
        }

        if (part_ok && !(cl_disable_particles->integer & NOPART_GRENADE_EXPLOSION)) {
            CL_Q2PX_ProjectileParticlesBegin();
            CL_ExplosionParticles(PFAM_EXPLOSION_GRENADE, te.pos1);
            CL_Q2PX_ProjectileParticlesEnd();
        }

        if (te.type == TE_GRENADE_EXPLOSION_WATER)
            S_StartSound(te.pos1, 0, 0, cl_sfx_watrexp, 1, ATTN_NORM, 0);
        else
            S_StartSound(te.pos1, 0, 0, cl_sfx_grenexp, 1, ATTN_NORM, 0);
        {
            vec3_t local_start;
            weapon_sound_group_t local_wsg =
                CL_ResolveLocalExplosiveImpact(te.pos1, false, local_start);
            weapon_sound_group_t visual_wsg = local_wsg == WSG_HANDGRENADE
                                            ? WSG_HANDGRENADE
                                            : WSG_GRENADELAUNCHER;
            CL_AVFX_ExplosiveImpact(visual_wsg, local_wsg,
                                    local_wsg != WSG_NONE ? local_start : NULL,
                                    te.pos1, te.dir);
        }
        break;
    }

    case TE_EXPLOSION2:
    case TE_EXPLOSION2_NL:
        ex = CL_PlainExplosion();
        ex->q2px_projectile_reflect = true;
        ex->frames = 19;
        ex->baseframe = 30;
        if (te.type == TE_EXPLOSION2_NL)
            ex->light = 0;
        CL_Q2PX_ProjectileParticlesBegin();
        CL_ExplosionParticles(PFAM_EXPLOSION_GENERIC, te.pos1);
        CL_Q2PX_ProjectileParticlesEnd();
        S_StartSound(te.pos1, 0, 0, cl_sfx_grenexp, 1, ATTN_NORM, 0);
        break;

    case TE_ROCKET_EXPLOSION:
    case TE_ROCKET_EXPLOSION_WATER:
    {
        /* Q2PRO-X weapon parts visibility — WFX refines the existing
         * GhostRocket_ShouldSuppressExplosion dedup. Legacy SKIP still
         * drops both visual and sound when a predicted explosion already
         * played (predicted owns the audio in that case). */
        bool is_own = GhostRocket_ShouldSuppressExplosion(te.pos1);
        bool rocket_visual = true;
        wfx_te_action_t vis_act = WFX_ClassifyTE(is_own, WFX_C_EXPLOSION_VISUAL);
        RocketDiag_Log("SERVER_EXPLOSION_DECISION", "type=%d match=%d action=%d skip=%d soundhandle=%d pos=%.3f,%.3f,%.3f",
            te.type, is_own, vis_act, vis_act == WFX_TE_SKIP,
            te.type == TE_ROCKET_EXPLOSION_WATER ? cl_sfx_watrexp : cl_sfx_rockexp, ROCKET_DIAG_XYZ(te.pos1));
        /* Q2PRO-X AVFX must see the physical impact even when the
         * legacy rocket explosion visual is suppressed by prediction.
         * Otherwise own rockets randomly miss water/snow impact marks. */
        {
            vec3_t local_start;
            weapon_sound_group_t local_wsg =
                CL_ResolveLocalExplosiveImpact(te.pos1, true, local_start);
            bool matched_context = local_wsg != WSG_NONE;
            /* Grenade_Explode uses TE_ROCKET_EXPLOSION while airborne.  Keep
             * the matched hand/launcher identity instead of forcing rocket. */
            weapon_sound_group_t visual_wsg =
                (local_wsg == WSG_HANDGRENADE
                 || local_wsg == WSG_GRENADELAUNCHER)
                ? local_wsg : WSG_ROCKETLAUNCHER;
            if (local_wsg == WSG_NONE && is_own)
                local_wsg = WSG_ROCKETLAUNCHER;
            rocket_visual = visual_wsg == WSG_ROCKETLAUNCHER;
            CL_AVFX_ExplosiveImpact(visual_wsg, local_wsg,
                                    matched_context ? local_start : NULL,
                                    te.pos1, te.dir);
        }
        if (vis_act == WFX_TE_SKIP)
            break;

        bool vis_ok   = (vis_act == WFX_TE_DRAW);
        bool part_ok  = WFX_AllowServer(is_own, WFX_C_EXPLOSION_PARTICLES);
        bool light_ok = WFX_AllowServer(is_own, WFX_C_EXPLOSION_LIGHT);

        if (vis_ok || light_ok) {
            ex = CL_PlainExplosion();
            ex->q2px_projectile_reflect = true;
            if (cl_disable_explosions->integer & NOEXP_ROCKET)
                ex->type = ex_light;
            if (cl_dlight_hacks->integer & DLHACK_SMALLER_EXPLOSION)
                ex->light = 200;
            if (!vis_ok)
                ex->type = ex_light;
            if (!light_ok)
                ex->light = 0;
        }

        if (part_ok && !(cl_disable_particles->integer & NOPART_ROCKET_EXPLOSION)) {
            if (vis_ok && rocket_visual && te.type == TE_ROCKET_EXPLOSION && !(cl_disable_explosions->integer & NOEXP_ROCKET))
                Trail_Blast(te.pos1);
            CL_Q2PX_ProjectileParticlesBegin();
            CL_ExplosionParticles(PFAM_EXPLOSION_ROCKET, te.pos1);
            CL_Q2PX_ProjectileParticlesEnd();
        }

        if (!is_own) {
            if (te.type == TE_ROCKET_EXPLOSION_WATER)
                S_StartSound(te.pos1, 0, 0, cl_sfx_watrexp, 1, ATTN_NORM, 0);
            else
                S_StartSound(te.pos1, 0, 0, cl_sfx_rockexp, 1, ATTN_NORM, 0);
        }
        break;
    }

    case TE_EXPLOSION1:
    case TE_EXPLOSION1_NL:
    case TE_PLASMA_EXPLOSION:
        ex = CL_PlainExplosion();
        ex->q2px_projectile_reflect = true;
        if (te.type == TE_EXPLOSION1_NL)
            ex->light = 0;
        CL_Q2PX_ProjectileParticlesBegin();
        CL_ExplosionParticles(PFAM_EXPLOSION_GENERIC, te.pos1);
        CL_Q2PX_ProjectileParticlesEnd();
        S_StartSound(te.pos1, 0, 0, cl_sfx_rockexp, 1, ATTN_NORM, 0);
        break;

    case TE_EXPLOSION1_NP:
        ex = CL_PlainExplosion();
        ex->q2px_projectile_reflect = true;
        S_StartSound(te.pos1, 0, 0, cl_sfx_rockexp, 1, ATTN_NORM, 0);
        break;

    case TE_EXPLOSION1_BIG:
        ex = CL_PlainExplosion();
        ex->q2px_projectile_reflect = true;
        ex->ent.model = cl_mod_explo4;
        ex->ent.scale = 2.0f;
        S_StartSound(te.pos1, 0, 0, cl_sfx_rockexp, 1, ATTN_NORM, 0);
        break;

    case TE_BFG_EXPLOSION:
        CL_BFGExplosion(te.pos1);
        /* Q2PRO-X 2026-05-12 — AVFX weapon impacts on water/puddles.
         * TE_BFG_EXPLOSION is the BFG secondary zap landing per damaged
         * entity, NOT the main ball impact.  We still call AVFX here
         * because the zap endpoint can land on water/snow/lava and that
         * reads as a small impact reaction. */
        /* A secondary zap owns its small water/material reaction but is not
         * the ball's principal world impact.  Authoring a full BFG crater for
         * every damaged entity both produced false craters and could starve
         * the pending queue before TE_BFG_BIGEXPLOSION arrived. */
        CL_AVFX_WeaponImpactAutoPath(WSG_BFG, te.pos1, te.dir, false);
        break;

    case TE_BFG_BIGEXPLOSION:
        CL_Q2PX_ProjectileParticlesBegin();
        CL_BFGExplosionParticles(te.pos1);
        CL_Q2PX_ProjectileParticlesEnd();
        /* Q2PRO-X 2026-05-12 (PO follow-up) — TE_BFG_BIGEXPLOSION is
         * the MAIN BFG ball impact at te.pos1.  Without this hook BFG
         * snow / water effects only fired via the secondary zap path
         * (TE_BFG_EXPLOSION above), which requires nearby damageable
         * entities — on PO's snow testing map that path was silent. */
        CL_AVFX_WeaponImpactAutoPath(WSG_BFG, te.pos1, te.dir, true);
        break;

    case TE_BFG_LASER:
        CL_ParseLaser(0xd0d1d2d3);
        break;

    case TE_BFG_ZAP:
        CL_ParseLaser(0xd0d1d2d3);
        CL_BFGExplosion(te.pos2);
        break;

    case TE_BUBBLETRAIL:
        CL_BubbleTrail(te.pos1, te.pos2);
        break;

    case TE_PARASITE_ATTACK:
    case TE_MEDIC_CABLE_ATTACK:
        VectorClear(te.offset);
        te.entity2 = 0;
        CL_ParseBeam(cl_mod_parasite_segment);
        break;

    case TE_BOSSTPORT:          // boss teleporting to station
        CL_BigTeleportParticles(te.pos1);
        S_StartSound(te.pos1, 0, 0, S_RegisterSound("misc/bigtele.wav"), 1, ATTN_NONE, 0);
        break;

    case TE_GRAPPLE_CABLE:
        te.entity2 = 0;
        CL_ParseBeam(cl_mod_grapple_cable);
        break;

    case TE_WELDING_SPARKS:
        CL_ParticleEffect2(PFAM_SERVER_SPARKS, te.pos1, te.dir,
                           te.color, te.count);

        ex = CL_AllocExplosion();
        VectorCopy(te.pos1, ex->ent.origin);
        ex->type = ex_flash;
        // note to self
        // we need a better no draw flag
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_BEAM;
        ex->start = cl.prevservertime;
        ex->light = 100 + (Q_rand() % 75);
        VectorSet(ex->lightcolor, 1.0f, 1.0f, 0.3f);
        ex->ent.model = cl_mod_flash;
        ex->frames = 2;
        break;

    case TE_GREENBLOOD:
        CL_ParticleEffect2(PFAM_BLOOD_GREEN, te.pos1, te.dir, 0xdf, 30);
        break;

    case TE_TUNNEL_SPARKS:
        CL_ParticleEffect3(PFAM_SERVER_SPARKS, te.pos1, te.dir,
                           te.color, te.count);
        break;

    case TE_LIGHTNING:
        S_StartSound(NULL, te.entity1, CHAN_WEAPON, cl_sfx_lightning, 1, ATTN_NORM, 0);
        VectorClear(te.offset);
        CL_ParseBeam(cl_mod_lightning);
        break;

    case TE_DEBUGTRAIL:
        CL_DebugTrail(te.pos1, te.pos2);
        break;

    case TE_PLAIN_EXPLOSION:
        CL_PlainExplosion();
        break;

    case TE_FLASHLIGHT:
        CL_Flashlight(te.entity1, te.pos1);
        break;

    case TE_FORCEWALL:
        CL_ForceWall(te.pos1, te.pos2, te.color);
        break;

    case TE_HEATBEAM:
        VectorSet(te.offset, 2, 7, -3);
        CL_ParsePlayerBeam(cl_mod_heatbeam);
        break;

    case TE_MONSTER_HEATBEAM:
        VectorClear(te.offset);
        CL_ParsePlayerBeam(cl_mod_heatbeam);
        break;

    case TE_HEATBEAM_SPARKS:
        CL_ParticleSteamEffect(PFAM_HEATBEAM_SPARKS, te.pos1, te.dir,
                               0x8, 50, 60);
        S_StartSound(te.pos1,  0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_HEATBEAM_STEAM:
        CL_ParticleSteamEffect(PFAM_HEATBEAM_STEAM, te.pos1, te.dir,
                               0xE0, 20, 60);
        S_StartSound(te.pos1,  0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_STEAM:
        CL_ParseSteam();
        break;

    case TE_BUBBLETRAIL2:
        CL_BubbleTrail2(te.pos1, te.pos2, 8);
        S_StartSound(te.pos1,  0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_MOREBLOOD:
        /* The gib-scale flesh event.  Same transaction as TE_BLOOD: it is the
         * strongest death evidence the protocol offers (TZ 6.4), so it must
         * reach the contact ledger before anything is drawn. */
        if (!CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_MOREBLOOD,
                                          te.pos1, te.dir))
            CL_ParticleEffect(PFAM_BLOOD_HEAVY, te.pos1, te.dir, 0xe8, 250);
        break;

    case TE_CHAINFIST_SMOKE:
        VectorSet(te.dir, 0, 0, 1);
        CL_ParticleSmokeEffect(PFAM_CHAINFIST_SMOKE, te.pos1, te.dir,
                               0, 20, 20);
        break;

    case TE_ELECTRIC_SPARKS:
        CL_ParticleEffect(PFAM_ELECTRIC_SPARKS, te.pos1, te.dir, 0x75, 40);
        //FIXME : replace or remove this sound
        S_StartSound(te.pos1, 0, 0, cl_sfx_lashit, 1, ATTN_NORM, 0);
        break;

    case TE_TRACKER_EXPLOSION:
        CL_ColorFlash(te.pos1, 0, 150, -1, -1, -1);
        CL_ColorExplosionParticles(te.pos1, 0, 1);
        S_StartSound(te.pos1, 0, 0, cl_sfx_disrexp, 1, ATTN_NORM, 0);
        break;

    case TE_TELEPORT_EFFECT:
    case TE_DBALL_GOAL:
        CL_TeleportParticles(te.pos1);
        break;

    case TE_WIDOWBEAMOUT:
        CL_ParseWidow();
        break;

    case TE_NUKEBLAST:
        CL_ParseNuke();
        break;

    case TE_WIDOWSPLASH:
        CL_WidowSplash();
        break;

    case TE_BERSERK_SLAM:
        CL_BerserkSlamParticles(te.pos1, te.dir);

        ex = CL_AllocExplosion();
        VectorCopy(te.pos1, ex->ent.origin);
        dirtoangles(ex->ent.angles);
        ex->type = ex_misc;
        ex->ent.model = cl_mod_explode;
        ex->ent.bloom_category = BLOOM_WEAPON_FX;
    ex->ent.flags = RF_FULLBRIGHT | RF_TRANSLUCENT;
        ex->ent.scale = 3;
        ex->ent.skinnum = 2;
        ex->start = cl.prevservertime;
        ex->light = 550;
        VectorSet(ex->lightcolor, 0.19f, 0.41f, 0.75f);
        ex->frames = 4;
        break;

    case TE_GRAPPLE_CABLE_2:
        VectorSet(te.offset, 9, 12, -3);
        CL_ParsePlayerBeam(cl_mod_grapple_cable);
        break;

    case TE_LIGHTNING_BEAM:
        VectorSet(te.offset, 0, 12, -12);
        CL_ParsePlayerBeam(cl_mod_lightning);
        break;

    case TE_POWER_SPLASH:
        CL_PowerSplash();
        break;

    case TE_DAMAGE_DEALT:
        /* Q2PRO-X 1.6 Player Contact Effects — the ONLY same-message
         * corroboration the protocol offers that WE dealt damage.  It is an
         * aggregate count with no target, weapon or hit point, so it is
         * evidence, never an attribution (TZ 3.1, 5.2). */
        CL_AVFX_Contact_NoteDamageDealt(te.count);
        /* Hit audio resolves once at the outer-message boundary, independently
         * of this visual marker and of ordinary blood/armor presentation. */
        if (te.count > 0 && cl_hit_markers->integer > 0) {
            if (WFX_Visible(WFX_SRC_OWN_SERVER, WFX_C_HIT_MARKERS)) {
                cl.hit_marker_time = cls.realtime;
                cl.hit_marker_count = te.count;
            }
        }
        break;

    default:
        Com_Error(ERR_DROP, "%s: bad type", __func__);
    }
}

/*
=================
CL_AddTEnts
=================
*/
void CL_AddTEnts(void)
{
    CL_AddBeams();
    CL_AddPlayerBeams();
    CL_AddExplosions();
    CL_ProcessSustain();
    CL_AddLasers();
}

/*
=================
CL_ClearTEnts
=================
*/
void CL_ClearTEnts(void)
{
    Trail_Clear();
    CL_HitSound_Reset();
    CL_ClearBeams();
    CL_ClearExplosions();
    CL_ClearLasers();
    CL_ClearSustains();
}

/* TEST-ONLY (Codex BLOCK-4 harness): drop every live laser so a leg's
 * baseline pair is provably beam-free without waiting out a latched
 * lifetime.  Production never calls this. */
static void CL_RailClear_f(void)
{
    CL_ClearLasers();
}

void CL_InitTEnts(void)
{
    Trail_Init();
    Cmd_AddCommand("cl_q2px_rail_clear", CL_RailClear_f);
    cl_bullet_impact_smoke = Cvar_Get("cl_bullet_impact_smoke", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_muzzleflashes = Cvar_Get("cl_muzzleflashes", "1", 0);
    cl_hit_markers = Cvar_Get("cl_hit_markers", "2", 0);
    CL_HitSound_Init();
    cl_q2px_rail_debug = Cvar_Get("cl_q2px_rail_debug", "0", 0);
    cl_railtrail_type = Cvar_Get("cl_railtrail_type", "0", 0);
    cl_railtrail_time = Cvar_Get("cl_railtrail_time", "1.0", 0);
    cl_railtrail_time->changed = cl_timeout_changed;
    cl_railtrail_time->changed(cl_railtrail_time);
    cl_railcore_color = Cvar_Get("cl_railcore_color", "red", 0);
    cl_railcore_color->changed = cl_railcore_color_changed;
    cl_railcore_color->generator = Com_Color_g;
    cl_railcore_color_changed(cl_railcore_color);
    cl_railcore_width = Cvar_Get("cl_railcore_width", "2", 0);
    cl_railspiral_color = Cvar_Get("cl_railspiral_color", "blue", 0);
    cl_railspiral_color->changed = cl_railspiral_color_changed;
    cl_railspiral_color->generator = Com_Color_g;
    cl_railspiral_color_changed(cl_railspiral_color);
    cl_railspiral_radius = Cvar_Get("cl_railspiral_radius", "3", 0);

    /* TZ #1 v3 hotfix #5b 2026-05-27 — register impact spark dlight
     * toggle EAGERLY (not lazy on first spark) so menu toggles before
     * any TE fires still attach the `CVAR_Q2PROXCFG_GLOBAL` flag and
     * the value persists across restarts.  GLOBAL, not LOCAL: the audited
     * manifest in `src/common/q2prox_config_ownership.c` declares this name
     * global, and registering it LOCAL made the local writer save a line the
     * next launch then refused to load (Codex 2026-08-09 §7 defect class). */
    cl_q2prox_spark_dlight = Cvar_Get("cl_q2prox_spark_dlight",
                                      "0",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}
