/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.4 SP Mutators P2M-A — Monster / model visual variants.
 *
 * Phase A scope (per Codex P2M phasing answers
 * `MD/reports/2026-05/report_chatgpt_2026-05-20_sp_mutators_p2m_phasing_answers.md`):
 *
 *   - master toggle + per-monster overall scale + tint;
 *   - foot-planted scaling via the new public refresh API
 *     `R_GetModelBounds()` reading the alias model's first-frame
 *     bbox `mins[2]` for the foot anchor;
 *   - shell / mod-skin tint precedence so we never fight an active
 *     visual effect;
 *   - deterministic per-(map, seed, modelindex, rounded_origin)
 *     variant identity that survives map reload + savegame restore;
 *   - `sp_monster_variants_info` console diagnostics;
 *   - SP-only gate mirroring `VI_GetPlayerScale()` semantics.
 *
 * NOT in Phase A (deferred to P2M-B):
 *
 *   - per-vertex alias-mesh shape deformation;
 *   - head/torso/limb proportion changes;
 *   - left/right asymmetry.
 *
 * The Phase A header is forward-compatible with P2M-B: the per-
 * entity variant key infrastructure can feed shape deformation
 * params without touching the public client API.
 */

#include "client.h"
#include "refresh/refresh.h"
#include "model_group.h"

/* Public API (declared inline-extern at call sites in
 * src/client/main.c and src/client/entities.c to match the existing
 * `CL_AVFX_*` / `Q2PROX_*` cross-TU pattern; `centity_state_t` is a
 * union typedef and cannot be cleanly forward-declared, which is why
 * a separate header would have to pull in `client.h` itself). */
void Q2PROX_MonsterVariants_Init(void);
void Q2PROX_MonsterVariants_FrameBegin(void);
void Q2PROX_MonsterVariants_ApplyToEntity(entity_t *ent,
                                          const centity_state_t *s1);

/* ---------------- cvars ---------------- */

static cvar_t *cl_sp_monster_variants;
static cvar_t *cl_sp_monster_variant_seed;
static cvar_t *cl_sp_monster_variant_strength;
static cvar_t *cl_sp_monster_variant_auto_scale;
static cvar_t *cl_sp_monster_variant_scale_min;
static cvar_t *cl_sp_monster_variant_scale_max;
static cvar_t *cl_sp_monster_variant_color;
static cvar_t *cl_sp_monster_variant_apply_bosses;
/* P2M-B 2026-05-20 — alias mesh shape / proportion deformation.  */
static cvar_t *cl_sp_monster_variant_shape;
static cvar_t *cl_sp_monster_variant_asymmetry;

/* ---------------- per-build state + diagnostics ---------------- */

#define Q2PROX_MV_FOOT_ANCHOR_FALLBACK_WU   24.0f
#define Q2PROX_MV_TINT_AMPLITUDE_MAX        0.5f    /* per-channel max ±50% at full strength × color */

/* P2M-A.1 hotfix 2026-05-20 — per-entity variant cache.  PO smoke
 * showed mid-animation flicker: scale and tint changed every frame
 * because the variant key was derived from the CURRENT `s1->origin`,
 * which moves as the monster animates.  Codex Q3 binding answer
 * already prescribed a client-side cache keyed by entity number —
 * implementing it now.  Variant key is computed ONCE per appearance
 * and reused for every subsequent frame until the entity disappears
 * for more than `Q2PROX_MV_APPEARANCE_GAP_FRAMES` consecutive frames
 * (then treated as respawn → fresh variant).
 *
 * Memory: MAX_EDICTS = 8192, sizeof(slot) = 12 bytes → ~96 KB static.
 * Reset on map change (with the rest of `s_state`). */
#define Q2PROX_MV_APPEARANCE_GAP_FRAMES     2

typedef struct {
    uint32_t variant_key;       /* stable per appearance */
    uint16_t modelindex;        /* matched on subsequent frames to detect class change */
    uint16_t last_seen_frame;   /* frame counter at last observation */
    bool     valid;             /* slot has data from a prior appearance */
    bool     shape_was_active;  /* P2M-B — sticky: once shape activated for this slot,
                                 *               don't double-count cumulative on later frames */
    uint8_t  pad[2];
} q2prox_mv_slot_t;

typedef enum {
    Q2PROX_MV_GATE_ACTIVE,
    Q2PROX_MV_GATE_DISABLED_CVAR,
    Q2PROX_MV_GATE_NOT_IN_LEVEL,
    Q2PROX_MV_GATE_DEMO_PLAYBACK,
    Q2PROX_MV_GATE_MULTIPLAYER,
} q2prox_mv_gate_t;

typedef struct {
    /* identity / session state */
    char     mapname[MAX_QPATH];
    uint32_t map_hash;
    uint32_t session_seed;       /* derived from seed cvar, or per-load random when seed==0 */
    bool     session_seed_was_random;
    q2prox_mv_gate_t gate_reason;
    bool     active;

    /* last-frame counters (reset per CL_AddPacketEntities) */
    int      f_seen_entities;
    int      f_classified_monsters;
    int      f_scaled;
    int      f_tinted;
    int      f_skipped_boss;
    int      f_skipped_non_monster;
    int      f_skipped_shell_tint;
    int      f_skipped_bounds;

    /* P2M-B 2026-05-20 — shape deformation per-frame counters (last
     * CL_AddPacketEntities pass).  See Codex Q8 binding answer for the
     * counter taxonomy.  `disabled` = both shape and asymmetry cvars
     * effectively zero; `bounds` = `R_GetModelBounds()` failed; the
     * counters are visibility-side estimates from the client; refresh
     * has not been wired to a separate `deformed` counter in the first
     * cut. */
    int      f_shape_eligible;
    int      f_shape_active;
    int      f_shape_skipped_disabled;
    int      f_shape_skipped_bounds;
    int      f_shape_skipped_inactive_key;
    int      f_shape_skipped_unsupported;

    /* cumulative last-map counter — counts UNIQUE monster instance
     * appearances on this map.  Incremented only the first frame a
     * classified-monster entity slot is observed (or when its model
     * changes / it returns after an appearance gap → "new individual
     * on respawn" per Codex Q3).  Reset on map change. */
    int      c_unique_monsters;

    /* P2M-B 2026-05-20 — cumulative count of unique monster instances
     * that were ever shape-deformed on this map.  Incremented only on
     * the first frame a slot transitions to shape-active.  Reset on
     * map change. */
    int      c_shape_instances;

    /* P2M-A.1 hotfix — per-entity-slot variant cache + monotonic
     * frame counter for appearance-gap detection. */
    uint16_t frame_counter;
    q2prox_mv_slot_t slots[MAX_EDICTS];
} q2prox_mv_state_t;

static q2prox_mv_state_t s_state;

/* ---------------- hash helpers ---------------- */

static uint32_t q2prox_mv_fnv1a_bytes(uint32_t seed, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = seed;
    while (n--) {
        h ^= *p++;
        h *= 0x01000193U;
    }
    return h;
}

static uint32_t q2prox_mv_fnv1a_str(uint32_t seed, const char *s)
{
    return q2prox_mv_fnv1a_bytes(seed, s, strlen(s));
}

static uint32_t q2prox_mv_mix(uint32_t a, uint32_t b)
{
    uint32_t h = a + b * 0x9E3779B1U;
    h ^= h >> 15;
    h *= 0x85EBCA77U;
    h ^= h >> 13;
    h *= 0xC2B2AE3DU;
    h ^= h >> 16;
    return h;
}

static float q2prox_mv_unit_signed(uint32_t h)
{
    uint32_t mag = (h >> 8) & 0x00FFFFFFU;
    float u = (float)mag * (1.0f / 16777216.0f);    /* [0, 1) */
    return (h & 1U) ? -u : u;
}

/* ---------------- monster classification ---------------- */

/* Conservative boss prefix list — matches the boss-tier conceptual
 * roster from `q2prox_sp_mutator.c::s_monster_table`. */
static const char *const s_boss_model_prefixes[] = {
    "models/monsters/boss1/",
    "models/monsters/boss2/",
    "models/monsters/boss3/",
    "models/monsters/boss3_",
    "models/monsters/boss5/",
    "models/monsters/supertank/",
    "models/monsters/jorg/",
    "models/monsters/makron/",
};

static const char *q2prox_mv_model_path(int modelindex)
{
    if (modelindex <= 0)
        return NULL;
    return cl.configstrings[cl.csr.models + modelindex];
}

static bool q2prox_mv_is_monster_model(const char *path)
{
    return path && Q_strncasecmp(path, "models/monsters/",
                                  sizeof("models/monsters/") - 1) == 0;
}

static bool q2prox_mv_is_boss_model(const char *path)
{
    if (!path) return false;
    for (int i = 0; i < (int)q_countof(s_boss_model_prefixes); i++) {
        const char *prefix = s_boss_model_prefixes[i];
        if (Q_strncasecmp(path, prefix, strlen(prefix)) == 0)
            return true;
    }
    return false;
}

/* ---------------- gate ---------------- */

static bool q2prox_mv_gate_check(q2prox_mv_gate_t *out_reason)
{
    if (!cl_sp_monster_variants || !cl_sp_monster_variants->integer) {
        *out_reason = Q2PROX_MV_GATE_DISABLED_CVAR;
        return false;
    }
    if (cls.state != ca_active) {
        *out_reason = Q2PROX_MV_GATE_NOT_IN_LEVEL;
        return false;
    }
    if (cls.demo.playback) {
        *out_reason = Q2PROX_MV_GATE_DEMO_PLAYBACK;
        return false;
    }
    if (cl.maxclients > 1) {
        *out_reason = Q2PROX_MV_GATE_MULTIPLAYER;
        return false;
    }
    *out_reason = Q2PROX_MV_GATE_ACTIVE;
    return true;
}

/* ---------------- variant key ---------------- */

/* P2M-A.1 hotfix 2026-05-20: variant key is computed ONCE per entity
 * appearance and cached in `s_state.slots[ent_num]`.  Inputs:
 *   - map_hash + session_seed → per-(map, seed) layout.
 *   - entity number → stable identity per slot for the duration of
 *     this appearance.
 *   - modelindex → distinguishes a respawned monster of a different
 *     class in the same slot.
 *   - rounded origin at FIRST observation → stable spatial identity
 *     anchor for static SP campaign monsters (savegame restore
 *     reproduces the same key because origin is serialized; the
 *     entity number is also preserved by the standard Q2 saver).
 *
 * The current frame's `s1->origin` is intentionally NOT consulted
 * after the first appearance — monsters animate, walk and slide, so
 * origin changes every frame.  Using it would re-hash the variant
 * mid-animation (the bug PO caught at smoke step 1 / 5). */
static uint32_t q2prox_mv_compute_variant_key(const centity_state_t *s1)
{
    uint32_t key = s_state.map_hash;
    key = q2prox_mv_mix(key, s_state.session_seed);
    key = q2prox_mv_mix(key, (uint32_t)s1->number);
    key = q2prox_mv_mix(key, (uint32_t)s1->modelindex);
    key = q2prox_mv_mix(key, (uint32_t)(int32_t)floorf(s1->origin[0]));
    key = q2prox_mv_mix(key, (uint32_t)(int32_t)floorf(s1->origin[1]));
    key = q2prox_mv_mix(key, (uint32_t)(int32_t)floorf(s1->origin[2]));
    return key;
}

/* ---------------- scale computation ---------------- */

static float q2prox_mv_compute_scale(uint32_t variant_key)
{
    if (!cl_sp_monster_variant_auto_scale ||
        !cl_sp_monster_variant_auto_scale->integer)
        return 1.0f;

    const float strength = cl_sp_monster_variant_strength
        ? Q_clipf(cl_sp_monster_variant_strength->value, 0.0f, 100.0f)
        : 0.0f;
    if (strength <= 0.0f)
        return 1.0f;

    const float strength_frac = strength / 100.0f;

    float scale_min = cl_sp_monster_variant_scale_min
        ? cl_sp_monster_variant_scale_min->value : 0.85f;
    float scale_max = cl_sp_monster_variant_scale_max
        ? cl_sp_monster_variant_scale_max->value : 1.20f;

    /* Defensive swap if user inverted the range. */
    if (scale_min > scale_max) {
        float t = scale_min;
        scale_min = scale_max;
        scale_max = t;
    }
    /* Clamp to a sane envelope.  TZ allows wide experimental range
     * 0.1..10 but extreme values are clamped here to avoid degenerate
     * matrices in the renderer. */
    scale_min = Q_clipf(scale_min, 0.10f, 10.0f);
    scale_max = Q_clipf(scale_max, 0.10f, 10.0f);

    /* Random in [-1, +1] split into negative (down to scale_min) and
     * positive (up to scale_max) deviations, scaled by strength_frac. */
    const float u = q2prox_mv_unit_signed(q2prox_mv_mix(variant_key, 0));
    float scale;
    if (u < 0.0f) {
        const float down_dev = 1.0f - scale_min;     /* >= 0 */
        scale = 1.0f + u * down_dev * strength_frac;
    } else {
        const float up_dev = scale_max - 1.0f;       /* >= 0 */
        scale = 1.0f + u * up_dev * strength_frac;
    }
    return scale;
}

/* ---------------- tint computation ---------------- */

static color_t q2prox_mv_compute_tint(uint32_t variant_key)
{
    color_t out;
    out.u32 = 0xFFFFFFFFu;    /* neutral white default */

    const float strength = cl_sp_monster_variant_strength
        ? Q_clipf(cl_sp_monster_variant_strength->value, 0.0f, 100.0f)
        : 0.0f;
    const float color    = cl_sp_monster_variant_color
        ? Q_clipf(cl_sp_monster_variant_color->value, 0.0f, 100.0f)
        : 0.0f;
    if (strength <= 0.0f || color <= 0.0f)
        return out;

    const float amplitude = (strength / 100.0f) * (color / 100.0f) *
                             Q2PROX_MV_TINT_AMPLITUDE_MAX;

    const float r = 1.0f + q2prox_mv_unit_signed(q2prox_mv_mix(variant_key, 1)) * amplitude;
    const float g = 1.0f + q2prox_mv_unit_signed(q2prox_mv_mix(variant_key, 2)) * amplitude;
    const float b = 1.0f + q2prox_mv_unit_signed(q2prox_mv_mix(variant_key, 3)) * amplitude;

    const float rc = Q_clipf(r, 0.0f, 1.0f);
    const float gc = Q_clipf(g, 0.0f, 1.0f);
    const float bc = Q_clipf(b, 0.0f, 1.0f);

    out.u8[0] = (uint8_t)(rc * 255.0f);
    out.u8[1] = (uint8_t)(gc * 255.0f);
    out.u8[2] = (uint8_t)(bc * 255.0f);
    out.u8[3] = 255;
    return out;
}

/* ---------------- session seed ---------------- */

static uint32_t q2prox_mv_make_session_seed(uint32_t map_hash)
{
    /* Mix the engine time so each map load with `seed 0` produces a
     * different visual layout.  Hash through the map_hash so different
     * maps don't accidentally collide on the same time tick. */
    uint32_t t = (uint32_t)Sys_Milliseconds();
    return q2prox_mv_mix(map_hash, t ? t : 0xDEADBEEFu);
}

/* ---------------- map-load detection + frame begin ---------------- */

void Q2PROX_MonsterVariants_FrameBegin(void)
{
    /* per-frame counter reset */
    s_state.f_seen_entities = 0;
    s_state.f_classified_monsters = 0;
    s_state.f_scaled = 0;
    s_state.f_tinted = 0;
    s_state.f_skipped_boss = 0;
    s_state.f_skipped_non_monster = 0;
    s_state.f_skipped_shell_tint = 0;
    s_state.f_skipped_bounds = 0;
    s_state.f_shape_eligible = 0;
    s_state.f_shape_active = 0;
    s_state.f_shape_skipped_disabled = 0;
    s_state.f_shape_skipped_bounds = 0;
    s_state.f_shape_skipped_inactive_key = 0;
    s_state.f_shape_skipped_unsupported = 0;

    /* map-change detection: pull current mapname from cl.mapname
     * (set by CL_ParseServerData on map load).  When it changes,
     * reset cumulative counters and refresh map_hash / session_seed. */
    if (cls.state == ca_active && cl.mapname[0]) {
        if (Q_strcasecmp(s_state.mapname, cl.mapname) != 0) {
            Q_strlcpy(s_state.mapname, cl.mapname, sizeof(s_state.mapname));
            s_state.map_hash = q2prox_mv_fnv1a_str(0x811C9DC5u,
                                                    s_state.mapname);

            const int user_seed = cl_sp_monster_variant_seed
                ? cl_sp_monster_variant_seed->integer : 0;
            if (user_seed == 0) {
                s_state.session_seed = q2prox_mv_make_session_seed(
                    s_state.map_hash);
                s_state.session_seed_was_random = true;
            } else {
                s_state.session_seed = (uint32_t)user_seed;
                s_state.session_seed_was_random = false;
            }

            s_state.c_unique_monsters = 0;
            s_state.c_shape_instances = 0;
            /* P2M-A.1 — invalidate the per-entity cache on map change
             * so a stale variant from the previous map doesn't carry
             * over (entity slot numbers ARE reused across maps). */
            memset(s_state.slots, 0, sizeof(s_state.slots));
            s_state.frame_counter = 0;
        }
    }

    /* P2M-A.1 — bump frame counter for appearance-gap detection in
     * ApplyToEntity.  uint16 wraparound is fine; only the delta vs
     * `last_seen_frame` is consulted and the gap threshold is small. */
    s_state.frame_counter++;

    /* Refresh gate reason for diagnostics every frame.  Cheap. */
    q2prox_mv_gate_t reason;
    s_state.active = q2prox_mv_gate_check(&reason);
    s_state.gate_reason = reason;
}

/* ---------------- per-entity hook ---------------- */

void Q2PROX_MonsterVariants_ApplyToEntity(entity_t *ent,
                                          const centity_state_t *s1)
{
    if (!ent || !s1)
        return;

    /* gl_modulate_group_*: this is the one per-entity seam between the
     * received state and the base draw (entities.c is held byte-identical by
     * the accepted prediction gate).  The group comes from the RECEIVED model
     * and pose, never from the override skin/model already on `ent`; linked
     * models, colour shells and highlight copies submitted afterwards from
     * this entity keep it.  Set on every entity, so nothing leaks. */
    ent->model_group = CL_ModelGroup_Classify(s1);

    /* P2M-B 2026-05-20 — Codex Q1 binding rule: explicitly clear the
     * shape deformation entity fields at function entry so that recycled
     * entities cannot carry stale state from a prior monster (or a prior
     * frame where shape was active but is now disabled).  All early
     * returns below leave shape fields cleared. */
    ent->q2prox_monster_variant_key   = 0;
    ent->q2prox_monster_shape_amount  = 0.0f;
    ent->q2prox_monster_asym_amount   = 0.0f;

    s_state.f_seen_entities++;

    if (!s_state.active)
        return;

    /* Classify via configstring prefix. */
    const char *path = q2prox_mv_model_path(s1->modelindex);
    if (!q2prox_mv_is_monster_model(path)) {
        s_state.f_skipped_non_monster++;
        return;
    }
    if (q2prox_mv_is_boss_model(path)) {
        const bool allow_bosses = cl_sp_monster_variant_apply_bosses &&
                                   cl_sp_monster_variant_apply_bosses->integer;
        if (!allow_bosses) {
            s_state.f_skipped_boss++;
            return;
        }
    }

    s_state.f_classified_monsters++;

    /* P2M-A.1 hotfix — variant cache lookup.  Reuse the existing
     * variant_key for this entity slot if it was seen recently with
     * the same model; otherwise compute fresh and increment the
     * unique-instances cumulative counter. */
    const int ent_num = s1->number;
    if (ent_num < 0 || ent_num >= MAX_EDICTS)
        return;
    q2prox_mv_slot_t *slot = &s_state.slots[ent_num];

    bool need_new_key = false;
    if (!slot->valid) {
        need_new_key = true;
    } else if (slot->modelindex != (uint16_t)s1->modelindex) {
        /* Different monster class spawned in this slot — likely a
         * respawn or game-DLL ent recycle.  Codex Q3 direction:
         * "new individual on respawn". */
        need_new_key = true;
    } else {
        /* Gap detection: if more than N consecutive frames passed
         * since the last observation, treat as a new appearance.
         * Handles uint16 wraparound by checking the absolute delta
         * via unsigned subtraction. */
        const uint16_t gap = (uint16_t)(s_state.frame_counter - slot->last_seen_frame);
        if (gap > Q2PROX_MV_APPEARANCE_GAP_FRAMES)
            need_new_key = true;
    }

    if (need_new_key) {
        slot->variant_key   = q2prox_mv_compute_variant_key(s1);
        slot->modelindex    = (uint16_t)s1->modelindex;
        slot->valid         = true;
        s_state.c_unique_monsters++;
    }
    slot->last_seen_frame = s_state.frame_counter;

    const uint32_t variant_key = slot->variant_key;

    /* --------- scale + foot-planting --------- */
    const float monster_scale = q2prox_mv_compute_scale(variant_key);
    if (fabsf(monster_scale - 1.0f) > 0.001f) {
        const float base = (ent->scale != 0.0f) ? ent->scale : 1.0f;
        ent->cull_scale = base;
        ent->scale = base * monster_scale;

        vec3_t mins;
        float anchor;
        if (R_GetModelBounds(ent->model, mins, NULL)) {
            anchor = fabsf(mins[2]);
            if (anchor < 1.0f) anchor = Q2PROX_MV_FOOT_ANCHOR_FALLBACK_WU;
        } else {
            anchor = Q2PROX_MV_FOOT_ANCHOR_FALLBACK_WU;
            s_state.f_skipped_bounds++;
        }

        const float shift = (monster_scale - 1.0f) * anchor;
        ent->origin[2]    += shift;
        ent->oldorigin[2] += shift;

        s_state.f_scaled++;
    }

    /* --------- tint --------- */
    /* Precedence per Codex Q5: skip on RF_SHELL_*; skip on mod-skin
     * conflict (which is player-only and won't normally hit monsters
     * but defensive — mods may extend skin paths).  Otherwise apply
     * RF_ENTITY_COLOR + ent.rgba.  mesh.c's setup_color() already
     * prioritizes RF_SHELL_MASK over RF_ENTITY_COLOR, but counting
     * the skip here keeps diagnostics honest. */
    if (ent->flags & RF_SHELL_MASK) {
        s_state.f_skipped_shell_tint++;
    } else {
        const color_t tint = q2prox_mv_compute_tint(variant_key);
        if (tint.u32 != 0xFFFFFFFFu) {
            ent->rgba = tint;
            ent->flags |= RF_ENTITY_COLOR;
            s_state.f_tinted++;
        }
    }

    /* --------- shape / asymmetry (P2M-B) --------- */
    /* Codex binding (Q1/Q5/Q7):
     *   shape_amount = clamp(strength,0..100) * clamp(shape,0..100) / 10000
     *   asym_amount  = clamp(strength,0..100) * clamp(asym,0..100)  / 10000
     * Each entity counted as `eligible` here for diagnostics.  Skip cases:
     *   - both effective amounts zero       → f_shape_skipped_disabled
     *   - R_GetModelBounds() fails / no MD2 → f_shape_skipped_bounds
     * On success: set ent fields, conservatively expand cull_scale to
     * `max(existing-or-base, base*scale*1.30)` so frustum culling can't
     * clip the deformed silhouette tighter than the visible mesh. */
    s_state.f_shape_eligible++;

    const float strength = cl_sp_monster_variant_strength
        ? Q_clipf(cl_sp_monster_variant_strength->value, 0.0f, 100.0f) : 0.0f;
    const float shape_pct = cl_sp_monster_variant_shape
        ? Q_clipf(cl_sp_monster_variant_shape->value, 0.0f, 100.0f) : 0.0f;
    const float asym_pct = cl_sp_monster_variant_asymmetry
        ? Q_clipf(cl_sp_monster_variant_asymmetry->value, 0.0f, 100.0f) : 0.0f;

    const float shape_amount = (strength * shape_pct) * 0.0001f;
    const float asym_amount  = (strength * asym_pct)  * 0.0001f;

    if (shape_amount <= 0.0f && asym_amount <= 0.0f) {
        s_state.f_shape_skipped_disabled++;
        return;
    }

    /* Bounds gate — we already may have fetched bounds for foot-planting
     * above, but only inside the scale-active branch.  Fetch again here
     * since the shape codepath needs them independently of scale.  Cost
     * is one cache-hot model lookup; alias models are tiny. */
    vec3_t bmins, bmaxs;
    if (!R_GetModelBounds(ent->model, bmins, bmaxs)) {
        s_state.f_shape_skipped_bounds++;
        return;
    }

    ent->q2prox_monster_variant_key  = variant_key;
    ent->q2prox_monster_shape_amount = shape_amount;
    ent->q2prox_monster_asym_amount  = asym_amount;

    /* Conservative cull expansion (Codex Q5): once shape is active, the
     * mesh silhouette may grow slightly in XY.  Bump cull_scale to a
     * safe envelope.  base_cull is whatever was set above by P2M-A scale
     * (or the engine default if scale path skipped). */
    {
        const float base_scale = (ent->scale != 0.0f) ? ent->scale : 1.0f;
        const float base_cull  = (ent->cull_scale != 0.0f) ? ent->cull_scale : base_scale;
        const float safe_cull  = base_scale * 1.30f;
        if (safe_cull > base_cull)
            ent->cull_scale = safe_cull;
    }

    s_state.f_shape_active++;
    if (!slot->shape_was_active) {
        slot->shape_was_active = true;
        s_state.c_shape_instances++;
    }
}

/* ---------------- diagnostics ---------------- */

static const char *q2prox_mv_gate_string(q2prox_mv_gate_t r)
{
    switch (r) {
    case Q2PROX_MV_GATE_ACTIVE:          return "active";
    case Q2PROX_MV_GATE_DISABLED_CVAR:   return "disabled (cl_sp_monster_variants 0)";
    case Q2PROX_MV_GATE_NOT_IN_LEVEL:    return "no active level";
    case Q2PROX_MV_GATE_DEMO_PLAYBACK:   return "demo playback";
    case Q2PROX_MV_GATE_MULTIPLAYER:     return "multiplayer (cl.maxclients > 1)";
    }
    return "?";
}

static void Q2PROX_MonsterVariants_Info_f(void)
{
    const int user_seed = cl_sp_monster_variant_seed
        ? cl_sp_monster_variant_seed->integer : 0;

    float scale_min = cl_sp_monster_variant_scale_min
        ? cl_sp_monster_variant_scale_min->value : 0.85f;
    float scale_max = cl_sp_monster_variant_scale_max
        ? cl_sp_monster_variant_scale_max->value : 1.20f;
    if (scale_min > scale_max) { float t = scale_min; scale_min = scale_max; scale_max = t; }

    Com_Printf("--- SP Monster Variants Info (Q2PRO-X 1.4 P2M-A + P2M-B) ---\n");
    Com_Printf("master:                %d (%s)\n",
               cl_sp_monster_variants ? cl_sp_monster_variants->integer : 0,
               q2prox_mv_gate_string(s_state.gate_reason));
    Com_Printf("strength:              %.1f / 100\n",
               cl_sp_monster_variant_strength ? cl_sp_monster_variant_strength->value : 0);
    Com_Printf("auto scale:            %d\n",
               cl_sp_monster_variant_auto_scale ? cl_sp_monster_variant_auto_scale->integer : 0);
    Com_Printf("scale range:           %.3f .. %.3f (effective after swap/clamp)\n",
               scale_min, scale_max);
    Com_Printf("color strength:        %.1f / 100\n",
               cl_sp_monster_variant_color ? cl_sp_monster_variant_color->value : 0);
    Com_Printf("apply to bosses:       %d\n",
               cl_sp_monster_variant_apply_bosses ? cl_sp_monster_variant_apply_bosses->integer : 0);
    Com_Printf("shape strength:        %.1f / 100\n",
               cl_sp_monster_variant_shape ? cl_sp_monster_variant_shape->value : 0);
    Com_Printf("asymmetry strength:    %.1f / 100\n",
               cl_sp_monster_variant_asymmetry ? cl_sp_monster_variant_asymmetry->value : 0);

    Com_Printf("\n");
    Com_Printf("map:                   %s\n",
               s_state.mapname[0] ? s_state.mapname : "<none>");
    Com_Printf("user seed:             %d\n", user_seed);
    Com_Printf("effective session seed: 0x%08x (%s)\n",
               s_state.session_seed,
               s_state.session_seed_was_random
                 ? "random per-map-load (user seed=0)"
                 : "from user seed");

    Com_Printf("\n");
    Com_Printf("last frame:\n");
    Com_Printf("  seen entities:       %d\n",  s_state.f_seen_entities);
    Com_Printf("  classified monsters: %d\n",  s_state.f_classified_monsters);
    Com_Printf("  scaled:              %d\n",  s_state.f_scaled);
    Com_Printf("  tinted:              %d\n",  s_state.f_tinted);
    Com_Printf("  skipped boss:        %d\n",  s_state.f_skipped_boss);
    Com_Printf("  skipped non-monster: %d\n",  s_state.f_skipped_non_monster);
    Com_Printf("  skipped shell tint:  %d (shell precedence)\n",
               s_state.f_skipped_shell_tint);
    Com_Printf("  skipped bounds:      %d (R_GetModelBounds fallback)\n",
               s_state.f_skipped_bounds);
    Com_Printf("  shape eligible:      %d\n",  s_state.f_shape_eligible);
    Com_Printf("  shape active:        %d\n",  s_state.f_shape_active);
    Com_Printf("  shape skipped:       disabled=%d bounds=%d (deform applied refresh-side)\n",
               s_state.f_shape_skipped_disabled,
               s_state.f_shape_skipped_bounds);

    Com_Printf("\n");
    Com_Printf("cumulative this map:\n");
    Com_Printf("  unique monster instances: %d\n",  s_state.c_unique_monsters);
    Com_Printf("  shape instances:          %d (first activation per slot)\n",
               s_state.c_shape_instances);
    Com_Printf("  (counts first observation per entity slot;\n");
    Com_Printf("   re-counts the slot after a >%u-frame gap = respawn)\n",
               (unsigned)Q2PROX_MV_APPEARANCE_GAP_FRAMES);
    Com_Printf("------------------------------------------------------------\n");
}

/* ---------------- registration ---------------- */

void Q2PROX_MonsterVariants_Init(void)
{
    cl_sp_monster_variants = Cvar_Get("cl_sp_monster_variants", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_seed = Cvar_Get("cl_sp_monster_variant_seed", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_strength = Cvar_Get("cl_sp_monster_variant_strength", "35",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_auto_scale = Cvar_Get("cl_sp_monster_variant_auto_scale", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_scale_min = Cvar_Get("cl_sp_monster_variant_scale_min", "0.85",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_scale_max = Cvar_Get("cl_sp_monster_variant_scale_max", "1.20",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_color = Cvar_Get("cl_sp_monster_variant_color", "30",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_apply_bosses = Cvar_Get("cl_sp_monster_variant_apply_bosses", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* P2M-B 2026-05-20 — alias mesh shape / asymmetry deformation cvars. */
    cl_sp_monster_variant_shape = Cvar_Get("cl_sp_monster_variant_shape", "25",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_sp_monster_variant_asymmetry = Cvar_Get("cl_sp_monster_variant_asymmetry", "15",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_AddCommand("sp_monster_variants_info", Q2PROX_MonsterVariants_Info_f);

    /* Initial gate snapshot for sp_monster_variants_info before any
     * map load.  FrameBegin will refresh it later. */
    q2prox_mv_gate_t r;
    q2prox_mv_gate_check(&r);
    s_state.gate_reason = r;
}
