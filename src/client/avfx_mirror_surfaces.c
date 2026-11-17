/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_mirror_surfaces.c — Q2PRO-X 1.5 AVFX Mirror Surfaces (client half).
 * See avfx_mirror_surfaces.h.  Registers the mirror cvar family, owns the
 * configured/active gates, classifies the shared neutral Surface Inventory into
 * floor/wall connected coplanar receiver groups (NO second raw-BSP scan), feeds
 * immutable candidate descriptors to the refresh renderer, drives the single
 * source-level puddle/snow conflict policy, holds the mirror-only local body
 * feed, and prints diagnostics.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_surface_inventory.h"
#include "avfx_mirror_surfaces.h"
#include "common/q2prox_surface_topology.h"
#include "system/system.h"

/* --------------------------------------------------------------------- */
/* Cvars */

#define MS_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

static cvar_t *cl_avfx_surface_mirror;                         /* master, 0 */
static cvar_t *cl_avfx_surface_mirror_floors;                  /* 1 */
static cvar_t *cl_avfx_surface_mirror_walls;                   /* 0 */
static cvar_t *cl_avfx_surface_mirror_floor_slope_max;         /* 65 */

static cvar_t *cl_avfx_surface_mirror_scene_reflection;        /* 1 */
static cvar_t *cl_avfx_surface_mirror_scene_reflection_strength;   /* 0.90 */
static cvar_t *cl_avfx_surface_mirror_scene_reflection_quality;    /* 2 */
static cvar_t *cl_avfx_surface_mirror_roughness;              /* 0.00 */
static cvar_t *cl_avfx_surface_mirror_surface_objects;        /* 1 */

static cvar_t *cl_avfx_surface_mirror_model_reflection;          /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_strength; /* 0.80 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_weapons;  /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_armor;    /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_items;    /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_actors;   /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_ships;    /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_meteors;  /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_comets;   /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_planets;  /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_surface_volumes; /* 0 */
static cvar_t *cl_avfx_surface_mirror_model_reflection_projectiles;     /* 0 */

static cvar_t *cl_avfx_surface_mirror_distance;               /* 4096 */
static cvar_t *cl_avfx_surface_mirror_debug;                 /* 0 (hidden, flags 0) */

/* cl_avfx_world is registered/owned by avfx.c; look it up lazily (order-safe). */
static cvar_t *ms_world_cvar;
static cvar_t *mirror_world_(void)
{
    if (!ms_world_cvar)
        ms_world_cvar = Cvar_FindVar("cl_avfx_world");
    return ms_world_cvar;
}

/* --------------------------------------------------------------------- */
/* Small helpers */

static float ms_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static int ms_clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* --------------------------------------------------------------------- */
/* Hard online policy (mirror floors/walls only; never puddles/water) */

typedef enum {
    MS_POLICY_UNSET = 0,
    MS_POLICY_DEMO,
    MS_POLICY_LOCAL,
    MS_POLICY_REMOTE_WAIT,
    MS_POLICY_REMOTE_DM0,
    MS_POLICY_REMOTE_DENIED,
    MS_POLICY_REMOTE_UNAVAILABLE,
} ms_policy_state_t;

static struct {
    ms_policy_state_t state;
    netadr_t endpoint;
    bool have_endpoint;
    int servercount;
    int attempts;
    unsigned started_ms;
    unsigned next_attempt_ms;
    const char *reason;
} ms_policy;

#define MS_POLICY_RETRY_MS       1500u
#define MS_POLICY_TIMEOUT_MS     6000u
#define MS_POLICY_REPROBE_MS    30000u
#define MS_POLICY_MAX_ATTEMPTS      3

static bool ms_time_reached_(unsigned now, unsigned deadline)
{
    return (int)(now - deadline) >= 0;
}

static void ms_policy_set_(ms_policy_state_t state, const char *reason)
{
    ms_policy.state = state;
    ms_policy.reason = reason;
}

static void ms_policy_reset_(void)
{
    memset(&ms_policy, 0, sizeof(ms_policy));
    ms_policy.reason = "not checked";
}

static const netadr_t *ms_current_endpoint_(void)
{
    if (cls.state >= ca_connected
        && cls.netchan.remote_address.type != NA_UNSPECIFIED)
        return &cls.netchan.remote_address;
    if (cls.serverAddress.type != NA_UNSPECIFIED)
        return &cls.serverAddress;
    return NULL;
}

static bool ms_base_requested_(void)
{
    cvar_t *w = mirror_world_();
    return CL_AVFX_MasterEnabled()
        && w && w->integer
        && cl_avfx_surface_mirror && cl_avfx_surface_mirror->integer
        && ((cl_avfx_surface_mirror_floors && cl_avfx_surface_mirror_floors->integer)
            || (cl_avfx_surface_mirror_walls && cl_avfx_surface_mirror_walls->integer));
}

static void ms_policy_send_(void)
{
    ms_policy.attempts++;
    ms_policy.next_attempt_ms = cls.realtime + MS_POLICY_RETRY_MS;
    CL_MirrorPolicySendStatus(&ms_policy.endpoint);
}

static void ms_policy_begin_remote_(const netadr_t *endpoint)
{
    ms_policy.endpoint = *endpoint;
    ms_policy.have_endpoint = true;
    ms_policy.servercount = cl.servercount;
    ms_policy.attempts = 0;
    ms_policy.started_ms = cls.realtime;
    ms_policy_set_(MS_POLICY_REMOTE_WAIT, "waiting for authoritative server status");
    ms_policy_send_();
}

static void ms_policy_frame_(void)
{
    if (Q2PROX_DemoVisualActive()) {
        ms_policy_set_(MS_POLICY_DEMO, "Demo Player");
        return;
    }

    const netadr_t *endpoint = ms_current_endpoint_();
    if (endpoint && NET_IsLocalAddress(endpoint)) {
        ms_policy_set_(MS_POLICY_LOCAL, "local loopback server");
        return;
    }

    if (cls.state != ca_active || !endpoint
        || (endpoint->type != NA_IP && endpoint->type != NA_IP6)) {
        ms_policy_set_(MS_POLICY_UNSET, "not in an active game");
        return;
    }

    if (!ms_policy.have_endpoint
        || !NET_IsEqualAdr(endpoint, &ms_policy.endpoint)
        || ms_policy.servercount != cl.servercount) {
        ms_policy_reset_();
        ms_policy.endpoint = *endpoint;
        ms_policy.have_endpoint = true;
        ms_policy.servercount = cl.servercount;
    }

    /* Do not generate status traffic unless the user actually requested
     * mirror floors/walls.  A pending/terminal decision remains fail-closed. */
    if (!ms_base_requested_())
        return;

    if (ms_policy.state == MS_POLICY_UNSET) {
        ms_policy_begin_remote_(endpoint);
        return;
    }

    if (ms_policy.state == MS_POLICY_REMOTE_WAIT) {
        if (ms_policy.attempts < MS_POLICY_MAX_ATTEMPTS
            && ms_time_reached_(cls.realtime, ms_policy.next_attempt_ms)) {
            ms_policy_send_();
        }
        if (cls.realtime - ms_policy.started_ms >= MS_POLICY_TIMEOUT_MS) {
            ms_policy.next_attempt_ms = cls.realtime + MS_POLICY_REPROBE_MS;
            ms_policy_set_(MS_POLICY_REMOTE_UNAVAILABLE,
                           "server status unavailable; mirrors fail closed");
        }
        return;
    }

    if (ms_policy.state == MS_POLICY_REMOTE_UNAVAILABLE
        && ms_time_reached_(cls.realtime, ms_policy.next_attempt_ms))
        ms_policy_begin_remote_(endpoint);
}

bool CL_AVFX_SurfaceMirrorContextAllowed(void)
{
    if (Q2PROX_DemoVisualActive())
        return true;

    const netadr_t *endpoint = ms_current_endpoint_();
    if (endpoint && NET_IsLocalAddress(endpoint))
        return true;

    return cls.state == ca_active
        && endpoint
        && ms_policy.have_endpoint
        && ms_policy.servercount == cl.servercount
        && NET_IsEqualAdr(endpoint, &ms_policy.endpoint)
        && ms_policy.state == MS_POLICY_REMOTE_DM0;
}

void CL_AVFX_MirrorSurfaces_OnServerStatus(const netadr_t *from,
                                           const char *infostring)
{
    if (ms_policy.state != MS_POLICY_REMOTE_WAIT
        || !ms_policy.have_endpoint || !from || !infostring
        || ms_policy.servercount != cl.servercount
        || !NET_IsEqualAdr(from, &ms_policy.endpoint))
        return;

    const char *deathmatch = Info_ValueForKey(infostring, "deathmatch");
    if (deathmatch && !strcmp(deathmatch, "0")) {
        ms_policy_set_(MS_POLICY_REMOTE_DM0,
                       "remote server authoritatively reports deathmatch 0");
    } else if (deathmatch && !strcmp(deathmatch, "1")) {
        ms_policy_set_(MS_POLICY_REMOTE_DENIED,
                       "remote deathmatch 1 server");
    } else {
        ms_policy_set_(MS_POLICY_REMOTE_DENIED,
                       "remote status lacks a valid deathmatch value");
    }
}

/* --------------------------------------------------------------------- */
/* Effective state */

bool CL_AVFX_SurfaceMirrorConfigured(void)
{
    return ms_base_requested_()
        && CL_AVFX_SurfaceMirrorContextAllowed();
}

bool CL_AVFX_SurfaceMirrorActive(void)
{
    return CL_AVFX_SurfaceMirrorConfigured()
        && cls.state == ca_active
        && cl.bsp != NULL;
}

bool CL_AVFX_MirrorSurfaceWanted(void)
{
    /* Prewarm superset — folds the master (Hard Rule #18), no ca_active/bsp. */
    return CL_AVFX_SurfaceMirrorConfigured();
}

/* Refresh-facing: mirror mode wants the world/static SSR color+depth snapshot
 * (captured by R_AvfxCaptureReflectIfNeeded).  Uses `configured` (not active) so
 * the snapshot is armed at render-setup before the mirror draw. */
bool CL_AVFX_MirrorSceneReflectWanted(void)
{
    return CL_AVFX_SurfaceMirrorConfigured()
        && cl_avfx_surface_mirror_scene_reflection
        && cl_avfx_surface_mirror_scene_reflection->integer;
}

/* Refresh-facing: mirror mode wants celestial bodies inside the planar reflected
 * camera.  This gate is also reused by Package-2 ingestion's separate mirror
 * opt-in; it never schedules the late puddle/water planet composite. */
bool CL_AVFX_MirrorPlanetReflectWanted(void)
{
    return CL_AVFX_SurfaceMirrorConfigured()
        && cl_avfx_surface_mirror_model_reflection
        && cl_avfx_surface_mirror_model_reflection->integer
        && cl_avfx_surface_mirror_model_reflection_planets
        && cl_avfx_surface_mirror_model_reflection_planets->integer;
}

/* Refresh-facing: mirror mode wants the reflected-MODEL capture pass (P3).
 * `configured` (not active) so the capture target is allocated at render-setup,
 * before the first mirror draw.  Requires the parent AND at least one category:
 * with every category off the pass must be exactly zero work (TZ/Codex), not an
 * empty render into a cleared target. */
bool CL_AVFX_MirrorModelReflectWanted(void)
{
    if (!CL_AVFX_SurfaceMirrorConfigured())
        return false;
    if (!cl_avfx_surface_mirror_model_reflection
        || !cl_avfx_surface_mirror_model_reflection->integer)
        return false;
    return (cl_avfx_surface_mirror_model_reflection_weapons && cl_avfx_surface_mirror_model_reflection_weapons->integer)
        || (cl_avfx_surface_mirror_model_reflection_armor   && cl_avfx_surface_mirror_model_reflection_armor->integer)
        || (cl_avfx_surface_mirror_model_reflection_items   && cl_avfx_surface_mirror_model_reflection_items->integer)
        || (cl_avfx_surface_mirror_model_reflection_actors  && cl_avfx_surface_mirror_model_reflection_actors->integer)
        || (cl_avfx_surface_mirror_model_reflection_ships   && cl_avfx_surface_mirror_model_reflection_ships->integer)
        || (cl_avfx_surface_mirror_model_reflection_meteors && cl_avfx_surface_mirror_model_reflection_meteors->integer)
        || (cl_avfx_surface_mirror_model_reflection_comets  && cl_avfx_surface_mirror_model_reflection_comets->integer)
        || (cl_avfx_surface_mirror_model_reflection_planets && cl_avfx_surface_mirror_model_reflection_planets->integer)
        || (cl_avfx_surface_mirror_model_reflection_surface_volumes && cl_avfx_surface_mirror_model_reflection_surface_volumes->integer)
        || (cl_avfx_surface_mirror_model_reflection_projectiles && cl_avfx_surface_mirror_model_reflection_projectiles->integer);
}

/* The planar target contains two independently composited layers.  Its lifetime
 * therefore cannot belong to the scene master alone: model-only reflection is a
 * valid configuration and must retain a transparent scene layer. */
bool CL_AVFX_MirrorCaptureWanted(void)
{
    return CL_AVFX_MirrorSceneReflectWanted()
        || CL_AVFX_MirrorModelReflectWanted();
}

/* Central source-level surface conflict policy.  Puddles and snow cover occupy
 * floor/slope receivers, so only the mirror floor category conflicts with
 * either.  Mirror walls can coexist with both.  Rain/snowfall weather, BSP
 * water and Grass stay live. */
bool CL_AVFX_SurfaceMirrorFloorConflictActive(void)
{
    return CL_AVFX_SurfaceMirrorActive()
        && cl_avfx_surface_mirror_floors
        && cl_avfx_surface_mirror_floors->integer;
}

bool CL_AVFX_SurfacePuddlesPermittedByMirror(void)
{
    return !CL_AVFX_SurfaceMirrorFloorConflictActive();
}
bool CL_AVFX_SurfaceSnowCoverPermittedByMirror(void)
{
    return !CL_AVFX_SurfaceMirrorFloorConflictActive();
}

/* --------------------------------------------------------------------- */
/* Effective settings resolve (with competitive clamp) */

bool CL_AVFX_MirrorSurfaces_GetEffective(avfx_mirror_effective_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!CL_AVFX_SurfaceMirrorConfigured())
        return false;

    out->floors = cl_avfx_surface_mirror_floors && cl_avfx_surface_mirror_floors->integer;
    out->walls  = cl_avfx_surface_mirror_walls  && cl_avfx_surface_mirror_walls->integer;
    out->floor_slope_max = cl_avfx_surface_mirror_floor_slope_max
        ? ms_clampf(cl_avfx_surface_mirror_floor_slope_max->value, 0.0f, 89.0f) : 65.0f;

    out->scene_reflection = cl_avfx_surface_mirror_scene_reflection
        && cl_avfx_surface_mirror_scene_reflection->integer;
    out->scene_strength = out->scene_reflection
        ? (cl_avfx_surface_mirror_scene_reflection_strength
            ? ms_clampf(cl_avfx_surface_mirror_scene_reflection_strength->value, 0.0f, 1.0f) : 0.90f)
        : 0.0f;
    out->roughness = cl_avfx_surface_mirror_roughness
        ? ms_clampf(cl_avfx_surface_mirror_roughness->value, 0.0f, 1.0f) : 0.0f;
    out->surface_objects = cl_avfx_surface_mirror_surface_objects
        && cl_avfx_surface_mirror_surface_objects->integer;

    out->model_parent = cl_avfx_surface_mirror_model_reflection
        && cl_avfx_surface_mirror_model_reflection->integer;
    out->model_strength = out->model_parent
        ? (cl_avfx_surface_mirror_model_reflection_strength
            ? ms_clampf(cl_avfx_surface_mirror_model_reflection_strength->value, 0.0f, 1.0f) : 0.80f)
        : 0.0f;
    out->cat_weapons = cl_avfx_surface_mirror_model_reflection_weapons && cl_avfx_surface_mirror_model_reflection_weapons->integer;
    out->cat_armor   = cl_avfx_surface_mirror_model_reflection_armor   && cl_avfx_surface_mirror_model_reflection_armor->integer;
    out->cat_items   = cl_avfx_surface_mirror_model_reflection_items   && cl_avfx_surface_mirror_model_reflection_items->integer;
    out->cat_actors  = cl_avfx_surface_mirror_model_reflection_actors  && cl_avfx_surface_mirror_model_reflection_actors->integer;
    out->cat_ships   = cl_avfx_surface_mirror_model_reflection_ships   && cl_avfx_surface_mirror_model_reflection_ships->integer;
    out->cat_meteors = cl_avfx_surface_mirror_model_reflection_meteors && cl_avfx_surface_mirror_model_reflection_meteors->integer;
    out->cat_comets  = cl_avfx_surface_mirror_model_reflection_comets  && cl_avfx_surface_mirror_model_reflection_comets->integer;
    out->cat_planets = cl_avfx_surface_mirror_model_reflection_planets && cl_avfx_surface_mirror_model_reflection_planets->integer;
    out->cat_surface_volumes = cl_avfx_surface_mirror_model_reflection_surface_volumes && cl_avfx_surface_mirror_model_reflection_surface_volumes->integer;
    out->cat_projectiles = cl_avfx_surface_mirror_model_reflection_projectiles && cl_avfx_surface_mirror_model_reflection_projectiles->integer;

    out->quality_raw = cl_avfx_surface_mirror_scene_reflection_quality
        ? ms_clampi(cl_avfx_surface_mirror_scene_reflection_quality->integer, 0, 4) : 2;
    out->distance_raw = cl_avfx_surface_mirror_distance
        ? ms_clampf(cl_avfx_surface_mirror_distance->value, 256.0f, 16384.0f) : 4096.0f;

    out->quality_eff  = out->quality_raw;
    out->distance_eff = out->distance_raw;

    /* Competitive clamp (TZ §7): never rewrites cvars, only clamps effective. */
    out->competitive = CL_AVFX_CompetitiveActive() ? 1 : 0;
    if (out->competitive) {
        if (out->quality_eff  > 1)      out->quality_eff  = 1;
        if (out->distance_eff > 1536.0f) out->distance_eff = 1536.0f;
    }
    return true;
}

/* --------------------------------------------------------------------- */
/* Receiver classification + candidate cache */

/* Minimum true polygon area (wu^2) for a mirror receiver group; drops
 * degenerate / near-zero-area candidates (Codex P0 correction 2.1). */
#define AVFX_MIRROR_MIN_AREA 1.0f

static avfx_mirror_candidate_t *ms_cand;
static int      ms_cand_count;
static int      ms_cand_cap;
static uint32_t ms_cand_gen;          /* bumps on each rebuild */
static uint32_t ms_cand_inv_gen;      /* inventory gen the cache was built under */
static float    ms_cand_slope_max;    /* floor_slope_max the cache was built under */
static bool     ms_cand_valid;

static struct {
    bool         active;
    const char  *why;
    uint32_t     inv_gen;
    int          inv_faces;
    int          inv_groups;
    int          eligible_floor;
    int          eligible_wall;
    int          cand_count;
    int          transition_resets;
    unsigned     build_us;
    int          quality_eff;
    float        distance_eff;
    int          competitive;
    const char  *last_skip_reason;
} ms_diag;

static bool ms_last_active;

static avfx_mirror_class_t ms_classify_(const vec3_t n, float cos_t)
{
    float nz = n[2];
    if (nz >= cos_t)
        return AVFX_MIRROR_CLASS_FLOOR_SLOPE;
    if (nz <= -cos_t)
        return AVFX_MIRROR_CLASS_CEILING;
    return AVFX_MIRROR_CLASS_WALL;
}

static void ms_cand_free(void)
{
    if (ms_cand) {
        Z_Free(ms_cand);
        ms_cand = NULL;
    }
    ms_cand_cap = 0;
    ms_cand_count = 0;
    ms_cand_valid = false;
    ms_cand_inv_gen = 0;
    ms_cand_slope_max = -1.0f;
}

static void ms_cand_reserve(int need)
{
    if (need <= ms_cand_cap)
        return;
    int cap = ms_cand_cap ? ms_cand_cap * 2 : 256;
    while (cap < need)
        cap *= 2;
    ms_cand = Z_Realloc(ms_cand, sizeof(*ms_cand) * cap);
    ms_cand_cap = cap;
}

/* Build the classified receiver candidate list from the shared inventory.
 * One candidate per connected coplanar inventory group that classifies as a
 * floor/slope or wall.  Ceilings are dropped.  Class comes from the immutable
 * original-BSP group normal (N_plane) — never a displaced normal.  Toggles are
 * NOT applied here (the refresh selection filters by class toggle); the cache is
 * keyed only on (inventory generation, floor_slope_max) so a toggle flip does
 * not rebuild it, and neither does camera motion. */
static void ms_build_candidates_(const avfx_surface_inventory_t *inv, float slope_max)
{
    unsigned t0 = Sys_Microseconds();
    ms_cand_count = 0;
    ms_diag.eligible_floor = 0;
    ms_diag.eligible_wall = 0;

    if (inv && inv->num_groups > 0 && inv->group_faces && inv->faces) {
        const float cos_t = cosf(DEG2RAD(ms_clampf(slope_max, 0.0f, 89.0f)));
        ms_cand_reserve(inv->num_groups);
        for (int g = 0; g < inv->num_groups; g++) {
            const avfx_inv_group_t *grp = &inv->groups[g];
            if (grp->num_faces <= 0)
                continue;
            /* Canonical group plane = first member face (deterministic order;
             * all members are coplanar to within the topology epsilon). */
            int fi0 = inv->group_faces[grp->first_face];
            if (fi0 < 0 || fi0 >= inv->num_faces)
                continue;
            const avfx_inv_face_t *f0 = &inv->faces[fi0];
            avfx_mirror_class_t cls = ms_classify_(f0->normal, cos_t);
            if (cls == AVFX_MIRROR_CLASS_CEILING || cls == AVFX_MIRROR_CLASS_NONE)
                continue;

            /* True orientation-independent group area (valid for walls; the
             * inventory's area_xy collapses to ~0 on a vertical wall and would
             * break eligibility/scoring — Codex P0 correction 2.1). */
            float area = 0.0f;
            for (int i = 0; i < grp->num_faces; i++) {
                int fi = inv->group_faces[grp->first_face + i];
                if (fi >= 0 && fi < inv->num_faces)
                    area += inv->faces[fi].surface_area;
            }
            /* Reject non-finite / near-zero receivers. */
            if (!isfinite(area) || area < AVFX_MIRROR_MIN_AREA
                || !isfinite(f0->dist)
                || !isfinite(f0->normal[0]) || !isfinite(f0->normal[1])
                || !isfinite(f0->normal[2]))
                continue;

            avfx_mirror_candidate_t *c = &ms_cand[ms_cand_count++];
            c->stable_id = (uint32_t)g;
            c->inventory_generation = inv->generation;
            c->connected_group = g;
            c->surface_class = cls;
            VectorCopy(f0->normal, c->normal);
            c->plane_dist = f0->dist;
            VectorCopy(grp->mins, c->bounds[0]);
            VectorCopy(grp->maxs, c->bounds[1]);
            c->first_face_ref = grp->first_face;
            c->num_face_refs = grp->num_faces;
            c->cluster_hint = f0->cluster;
            c->area = area;

            if (cls == AVFX_MIRROR_CLASS_FLOOR_SLOPE)
                ms_diag.eligible_floor++;
            else
                ms_diag.eligible_wall++;
        }
    }

    ms_cand_valid = true;
    ms_cand_inv_gen = inv ? inv->generation : 0;
    ms_cand_slope_max = slope_max;
    ms_cand_gen++;
    ms_diag.cand_count = ms_cand_count;
    ms_diag.build_us = Sys_Microseconds() - t0;
}

uint32_t CL_AVFX_MirrorSurfaces_CandidateGeneration(void)
{
    return ms_cand_valid ? ms_cand_gen : 0;
}
int CL_AVFX_MirrorSurfaces_GetCandidateCount(void)
{
    return ms_cand_valid ? ms_cand_count : 0;
}
const avfx_mirror_candidate_t *CL_AVFX_MirrorSurfaces_GetCandidates(void)
{
    return ms_cand_valid ? ms_cand : NULL;
}

/* Map a candidate's ref-th face to a BSP face index (cl.bsp->faces space, ==
 * gl_static.world.cache->faces for the renderer) via the shared inventory group
 * list.  Returns -1 for an out-of-range ref or a stale inventory generation (so
 * a refresh consumer never dereferences a rebuilt inventory). */
int CL_AVFX_MirrorSurfaces_CandidateFace(const avfx_mirror_candidate_t *c, int ref)
{
    if (!c || ref < 0 || ref >= c->num_face_refs)
        return -1;
    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Get();
    if (!inv || inv->generation != c->inventory_generation
        || !inv->group_faces || !inv->faces)
        return -1;
    int gf = c->first_face_ref + ref;
    if (gf < 0 || gf >= inv->num_group_faces)
        return -1;
    int fi = inv->group_faces[gf];
    if (fi < 0 || fi >= inv->num_faces)
        return -1;
    return inv->faces[fi].bsp_face_index;
}

int CL_AVFX_MirrorSurfaces_CandidateFacePolygon(const avfx_mirror_candidate_t *c,
                                                int ref, const vec3_t **out_verts)
{
    if (out_verts)
        *out_verts = NULL;
    if (!out_verts || !c || ref < 0 || ref >= c->num_face_refs)
        return 0;
    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Get();
    if (!inv || inv->generation != c->inventory_generation
        || !inv->group_faces || !inv->faces || !inv->verts)
        return 0;
    int gf = c->first_face_ref + ref;
    if (gf < 0 || gf >= inv->num_group_faces)
        return 0;
    int fi = inv->group_faces[gf];
    if (fi < 0 || fi >= inv->num_faces)
        return 0;
    const avfx_inv_face_t *face = &inv->faces[fi];
    if (face->num_verts < 3 || face->first_vert < 0
        || face->first_vert > inv->num_verts - face->num_verts)
        return 0;
    *out_verts = &inv->verts[face->first_vert];
    return face->num_verts;
}

/* --------------------------------------------------------------------- */
/* Mirror-only local first-person body feed */

static entity_t ms_local_body;
static entity_t ms_local_weapon;
static bool     ms_local_have;
static bool     ms_local_weapon_have;
static bool     ms_local_armed_this_cycle;   /* set by AddLocalPlayer, cleared by AddFrame */

void CL_AVFX_MirrorSurfaces_AddLocalPlayer(const struct entity_s *body,
                                           const struct entity_s *linked_weapon)
{
    if (!body)
        return;
    ms_local_body = *body;
    ms_local_have = true;
    if (linked_weapon) {
        ms_local_weapon = *linked_weapon;
        ms_local_weapon_have = true;
    } else {
        ms_local_weapon_have = false;
    }
    ms_local_armed_this_cycle = true;
}

bool CL_AVFX_MirrorSurfaces_GetLocalBody(const struct entity_s **out_body,
                                         const struct entity_s **out_weapon)
{
    if (out_weapon)
        *out_weapon = NULL;
    if (!ms_local_have)
        return false;
    if (out_body)
        *out_body = &ms_local_body;
    if (out_weapon && ms_local_weapon_have)
        *out_weapon = &ms_local_weapon;
    return true;
}

/* --------------------------------------------------------------------- */
/* Per-frame + lifecycle */

void CL_AVFX_MirrorSurfaces_AddFrame(void)
{
    /* Stale local-body clear: AddLocalPlayer runs earlier in this same frame
     * (inside CL_AddPacketEntities, before CL_AVFX_AddFrameVisuals).  If it did
     * not arm a body this cycle, the previous one is stale — drop it. */
    if (!ms_local_armed_this_cycle) {
        ms_local_have = false;
        ms_local_weapon_have = false;
    }
    ms_local_armed_this_cycle = false;

    /* Resolve the hard context before any configured/active/conflict gate.
     * This policy is deliberately absent from puddle/water reflection code. */
    ms_policy_frame_();

    ms_diag.last_skip_reason = NULL;

    bool now_active = CL_AVFX_SurfaceMirrorActive();
    if (now_active && !ms_last_active)
        ms_diag.transition_resets++;   /* mirrors the avfx.c conflict transition reset */
    ms_last_active = now_active;

    if (!now_active) {
        ms_diag.active = false;
        ms_diag.why = CL_AVFX_MasterEnabled()
            ? (CL_AVFX_SurfaceMirrorConfigured() ? "no world/not in map" : "mirror off")
            : "master off";
        ms_diag.cand_count = 0;
        return;
    }
    ms_diag.active = true;
    ms_diag.why = "active";

    avfx_mirror_effective_t e;
    CL_AVFX_MirrorSurfaces_GetEffective(&e);
    ms_diag.quality_eff = e.quality_eff;
    ms_diag.distance_eff = e.distance_eff;
    ms_diag.competitive = e.competitive;

    const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Ensure("mirror_frame");
    ms_diag.inv_gen = inv ? inv->generation : 0;
    ms_diag.inv_faces = inv ? inv->num_faces : 0;
    ms_diag.inv_groups = inv ? inv->num_groups : 0;

    uint32_t inv_gen = inv ? inv->generation : 0;
    if (!ms_cand_valid || inv_gen != ms_cand_inv_gen
        || e.floor_slope_max != ms_cand_slope_max)
        ms_build_candidates_(inv, e.floor_slope_max);
    ms_diag.cand_count = ms_cand_count;
}

void CL_AVFX_MirrorSurfaces_Reset(const char *reason)
{
    ms_cand_free();
    ms_local_have = false;
    ms_local_weapon_have = false;
    ms_local_armed_this_cycle = false;
    ms_last_active = false;
    ms_policy_reset_();
    ms_cand_gen++;   /* invalidate any refresh cache keyed on our generation */
    /* The mirror module is a pure consumer of the shared inventory; the owning
     * grass/inventory reset (map/disconnect) invalidates the inventory itself. */
    if (reason)
        Com_DPrintf("AVFX mirror surfaces reset: %s\n", reason);
}

void CL_AVFX_MirrorSurfaces_Shutdown(void)
{
    ms_cand_free();
    ms_local_have = false;
    ms_local_weapon_have = false;
    ms_policy_reset_();
}

/* --------------------------------------------------------------------- */
/* Diagnostics */

void CL_AVFX_MirrorSurfaces_PrintInfo(void)
{
    Com_Printf("  mirror: configured=%d active=%d master=%d floors=%d walls=%d\n",
               CL_AVFX_SurfaceMirrorConfigured() ? 1 : 0,
               ms_diag.active ? 1 : 0,
               CL_AVFX_MasterEnabled() ? 1 : 0,
               cl_avfx_surface_mirror_floors ? cl_avfx_surface_mirror_floors->integer : 0,
               cl_avfx_surface_mirror_walls ? cl_avfx_surface_mirror_walls->integer : 0);
    Com_Printf("  mirror: inventory_gen=%u faces_scanned=%d groups=%d "
               "eligible_floor=%d eligible_wall=%d candidates=%d\n",
               ms_diag.inv_gen, ms_diag.inv_faces, ms_diag.inv_groups,
               ms_diag.eligible_floor, ms_diag.eligible_wall, ms_diag.cand_count);
    Com_Printf("  mirror: quality_raw=%d quality_eff=%d distance_raw=%.0f distance_eff=%.0f "
               "competitive=%d build_us=%u\n",
               cl_avfx_surface_mirror_scene_reflection_quality
                   ? cl_avfx_surface_mirror_scene_reflection_quality->integer : 2,
               ms_diag.quality_eff,
               cl_avfx_surface_mirror_distance ? cl_avfx_surface_mirror_distance->value : 4096.0f,
               ms_diag.distance_eff,
               ms_diag.competitive, ms_diag.build_us);
    /* Report each conflict domain explicitly: wall-only mirrors suppress snow
     * cover but must leave puddles permitted.  *_eff is the real effective
     * surface-cover state computed by the same avfx.c gates. */
    Com_Printf("  mirror: puddle_conflict=%d snow_cover_conflict=%d puddles_permitted=%d snow_cover_permitted=%d "
               "puddles_eff=%d snow_cover_eff=%d transition_resets=%d\n",
               CL_AVFX_SurfaceMirrorFloorConflictActive() ? 1 : 0,
               CL_AVFX_SurfaceMirrorActive() ? 1 : 0,
               CL_AVFX_SurfacePuddlesPermittedByMirror() ? 1 : 0,
               CL_AVFX_SurfaceSnowCoverPermittedByMirror() ? 1 : 0,
               CL_AVFX_PuddlesEffectiveNow() ? 1 : 0,
               CL_AVFX_SnowCoverEffectiveNow() ? 1 : 0,
               ms_diag.transition_resets);
    Com_Printf("  mirror: debug=%d local_self=%d policy=%d policy_why=%s why=%s\n",
               cl_avfx_surface_mirror_debug ? cl_avfx_surface_mirror_debug->integer : 0,
               ms_local_have ? 1 : 0,
               (int)ms_policy.state,
               ms_policy.reason ? ms_policy.reason : "?",
               ms_diag.why ? ms_diag.why : "?");
    {
        /* refresh-side counters (faces drawn, draw us, program handles). */
        extern void R_AvfxMirrorSurfaces_PrintInfo(void);
        R_AvfxMirrorSurfaces_PrintInfo();
    }
}

static void ms_info_f(void)
{
    CL_AVFX_MirrorSurfaces_PrintInfo();
}

/* --------------------------------------------------------------------- */
/* Reset command */

static void avfx_defaults_surface_mirror_f(void)
{
    static const char *const names[] = {
        "cl_avfx_surface_mirror",
        "cl_avfx_surface_mirror_floors",
        "cl_avfx_surface_mirror_walls",
        "cl_avfx_surface_mirror_floor_slope_max",
        "cl_avfx_surface_mirror_scene_reflection",
        "cl_avfx_surface_mirror_scene_reflection_strength",
        "cl_avfx_surface_mirror_scene_reflection_quality",
        "cl_avfx_surface_mirror_roughness",
        "cl_avfx_surface_mirror_surface_objects",
        "cl_avfx_surface_mirror_model_reflection",
        "cl_avfx_surface_mirror_model_reflection_strength",
        "cl_avfx_surface_mirror_model_reflection_weapons",
        "cl_avfx_surface_mirror_model_reflection_armor",
        "cl_avfx_surface_mirror_model_reflection_items",
        "cl_avfx_surface_mirror_model_reflection_actors",
        "cl_avfx_surface_mirror_model_reflection_ships",
        "cl_avfx_surface_mirror_model_reflection_meteors",
        "cl_avfx_surface_mirror_model_reflection_comets",
        "cl_avfx_surface_mirror_model_reflection_planets",
        "cl_avfx_surface_mirror_model_reflection_surface_volumes",
        "cl_avfx_surface_mirror_model_reflection_projectiles",
        "cl_avfx_surface_mirror_distance",
        NULL,
    };
    /* Explicit user reset may reset enough cvars to trip the cfg mass-reset
     * guard; trust the next autosave (matches avfx_reset_list_). */
    CL_Q2ProxCfgArmTrustedReset();
    int n = 0;
    for (const char *const *p = names; *p; p++) {
        cvar_t *var = Cvar_FindVar(*p);
        if (!var || (var->flags & (CVAR_CUSTOM | CVAR_ROM)))
            continue;
        Cvar_SetByVar(var, var->default_string, FROM_CODE);
        n++;
    }
    /* debug cvar is intentionally NOT reset here (it is a hidden diagnostic). */
    Com_Printf("Q2PRO-X AVFX: mirror surface defaults - %d cvar%s reset.\n",
               n, n == 1 ? "" : "s");
}

/* --------------------------------------------------------------------- */
/* Registration */

void CL_AVFX_MirrorSurfaces_RegisterCvars(void)
{
    cl_avfx_surface_mirror                = Cvar_Get("cl_avfx_surface_mirror",                "0",    MS_FLAGS);
    cl_avfx_surface_mirror_floors         = Cvar_Get("cl_avfx_surface_mirror_floors",         "1",    MS_FLAGS);
    cl_avfx_surface_mirror_walls          = Cvar_Get("cl_avfx_surface_mirror_walls",          "0",    MS_FLAGS);
    cl_avfx_surface_mirror_floor_slope_max = Cvar_Get("cl_avfx_surface_mirror_floor_slope_max", "65", MS_FLAGS);

    cl_avfx_surface_mirror_scene_reflection          = Cvar_Get("cl_avfx_surface_mirror_scene_reflection",          "1",    MS_FLAGS);
    cl_avfx_surface_mirror_scene_reflection_strength = Cvar_Get("cl_avfx_surface_mirror_scene_reflection_strength", "0.90", MS_FLAGS);
    cl_avfx_surface_mirror_scene_reflection_quality  = Cvar_Get("cl_avfx_surface_mirror_scene_reflection_quality",  "2",    MS_FLAGS);
    cl_avfx_surface_mirror_roughness                 = Cvar_Get("cl_avfx_surface_mirror_roughness",                 "0.00", MS_FLAGS);
    cl_avfx_surface_mirror_surface_objects           = Cvar_Get("cl_avfx_surface_mirror_surface_objects",           "1",    MS_FLAGS);

    cl_avfx_surface_mirror_model_reflection          = Cvar_Get("cl_avfx_surface_mirror_model_reflection",          "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_strength = Cvar_Get("cl_avfx_surface_mirror_model_reflection_strength", "0.80", MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_weapons  = Cvar_Get("cl_avfx_surface_mirror_model_reflection_weapons",  "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_armor    = Cvar_Get("cl_avfx_surface_mirror_model_reflection_armor",    "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_items    = Cvar_Get("cl_avfx_surface_mirror_model_reflection_items",    "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_actors   = Cvar_Get("cl_avfx_surface_mirror_model_reflection_actors",   "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_ships    = Cvar_Get("cl_avfx_surface_mirror_model_reflection_ships",    "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_meteors  = Cvar_Get("cl_avfx_surface_mirror_model_reflection_meteors",  "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_comets   = Cvar_Get("cl_avfx_surface_mirror_model_reflection_comets",   "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_planets  = Cvar_Get("cl_avfx_surface_mirror_model_reflection_planets",  "0",    MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_surface_volumes = Cvar_Get("cl_avfx_surface_mirror_model_reflection_surface_volumes", "0", MS_FLAGS);
    cl_avfx_surface_mirror_model_reflection_projectiles = Cvar_Get("cl_avfx_surface_mirror_model_reflection_projectiles", "0", MS_FLAGS);

    cl_avfx_surface_mirror_distance          = Cvar_Get("cl_avfx_surface_mirror_distance",          "4096", MS_FLAGS);
    /* Hidden diagnostic: NOT archived, no menu row (mirrors cl_avfx_planet_reflection_debug). */
    cl_avfx_surface_mirror_debug             = Cvar_Get("cl_avfx_surface_mirror_debug",             "0",    0);

    ms_cand_slope_max = -1.0f;
}

void CL_AVFX_MirrorSurfaces_RegisterCommands(void)
{
    Cmd_AddCommand("cl_avfx_defaults_surface_mirror", avfx_defaults_surface_mirror_f);
    Cmd_AddCommand("avfx_surface_mirror_info", ms_info_f);
}
