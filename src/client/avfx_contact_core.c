/*
 * avfx_contact_core.c -- Q2PRO-X 1.6 AVFX Player Contact Effects pure core.
 *
 * Engine-free: the only headers are the C standard library and this module's
 * own interface.  No cvars, no filesystem, no GL, no wall clock, no logging.
 * The standalone behavioural test in tools/avfx_contact_core_test.c compiles
 * THIS translation unit, so a green test is a statement about production code.
 *
 * See avfx_contact_core.h for the responsibility split.
 */

#include "avfx_contact_core.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small vector helpers (local — the core never links engine math).     */
/* ------------------------------------------------------------------ */

static void vec_copy(const float src[3], float dst[3])
{
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
}

static float vec_dist(const float a[3], const float b[3])
{
    const float dx = a[0] - b[0];
    const float dy = a[1] - b[1];
    const float dz = a[2] - b[2];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static float clampf_(float v, float lo, float hi)
{
    if (!(v == v))          /* NaN never reaches a budget or a lifetime */
        return lo;
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static int clampi_(int v, int lo, int hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

/* Perpendicular distance from `p` to the ray (origin `o`, unit-ish `d`).
 * Behind the origin the distance to the origin itself is used, which is the
 * conservative answer for a shot that cannot have travelled backwards. */
static float ray_distance(const float o[3], const float d[3], const float p[3])
{
    float w[3];
    float len2, t, proj[3];

    w[0] = p[0] - o[0];
    w[1] = p[1] - o[1];
    w[2] = p[2] - o[2];

    len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    if (len2 <= 1e-6f)
        return vec_dist(o, p);

    t = (w[0] * d[0] + w[1] * d[1] + w[2] * d[2]) / len2;
    if (t <= 0.0f)
        return vec_dist(o, p);

    proj[0] = o[0] + d[0] * t;
    proj[1] = o[1] + d[1] * t;
    proj[2] = o[2] + d[2] * t;
    return vec_dist(proj, p);
}

/* Distance from `p` to the surface of an axis-aligned box; 0 when inside. */
static float box_surface_distance(const float mins[3], const float maxs[3],
                                  const float p[3])
{
    float acc = 0.0f;
    int i;

    for (i = 0; i < 3; i++) {
        float over = 0.0f;
        if (p[i] < mins[i])
            over = mins[i] - p[i];
        else if (p[i] > maxs[i])
            over = p[i] - maxs[i];
        acc += over * over;
    }
    return sqrtf(acc);
}

static bool box_contains_expanded(const float mins[3], const float maxs[3],
                                  const float p[3], float expand)
{
    int i;
    for (i = 0; i < 3; i++) {
        if (p[i] < mins[i] - expand || p[i] > maxs[i] + expand)
            return false;
    }
    return true;
}

/* 32-bit mix used for every deterministic seed.  No wall clock is involved. */
static uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

/* ------------------------------------------------------------------ */
/* Factory weapon profiles (TZ 8.4).                                   */
/* ------------------------------------------------------------------ */

static const q2px_contact_weapon_profile_t k_profiles[Q2PX_CW_COUNT] = {
    /* id                 live  corpse decal  vapor  nominal automatic */
    { "generic",          0.75f, 0.85f, 0.75f, false,  20.0f, false },
    { "blaster",          0.55f, 0.65f, 0.75f, false,  10.0f, false },
    { "shotgun",          1.15f, 1.10f, 1.20f, false,  24.0f, false },
    { "supershotgun",     1.45f, 1.25f, 1.45f, false,  40.0f, false },
    { "machinegun",       1.05f, 0.90f, 1.00f, false,   8.0f, true  },
    { "chaingun",         1.75f, 1.00f, 0.90f, false,   6.0f, true  },
    { "handgrenade",      0.85f, 1.70f, 1.50f, false,  60.0f, false },
    { "grenadelauncher",  0.85f, 1.80f, 1.60f, false,  60.0f, false },
    { "rocketlauncher",   0.85f, 1.90f, 1.80f, false, 100.0f, false },
    { "hyperblaster",     0.45f, 0.60f, 0.65f, false,  15.0f, true  },
    { "railgun",          0.90f, 1.10f, 1.60f, false, 100.0f, false },
    { "bfg",              0.00f, 0.00f, 2.00f, true,  200.0f, false },
};

const q2px_contact_weapon_profile_t *
q2px_contact_weapon_profile(q2px_contact_weapon_t weapon)
{
    if (weapon < 0 || weapon >= Q2PX_CW_COUNT)
        return &k_profiles[Q2PX_CW_GENERIC];
    return &k_profiles[weapon];
}

/* ------------------------------------------------------------------ */
/* Lifecycle.                                                          */
/* ------------------------------------------------------------------ */

void q2px_contact_core_reset(q2px_contact_core_t *core,
                             q2px_contact_reset_reason_t reason)
{
    q2px_contact_config_t saved;
    bool saved_valid;
    uint32_t generation;
    q2px_contact_own_blood_fn own_fn;
    void *own_user;

    if (!core)
        return;

    /* A reset clears transient state, not the configuration the Adapter
     * published for this frame — the caller resets INSIDE a frame. */
    saved = core->cfg;
    saved_valid = core->cfg_valid;
    generation = core->connection_generation;
    own_fn = core->own_blood_fn;
    own_user = core->own_blood_user;

    memset(core, 0, sizeof(*core));

    core->cfg = saved;
    core->cfg_valid = saved_valid;
    core->own_blood_fn = own_fn;
    core->own_blood_user = own_user;
    core->next_record_id = 1;

    /* A new connection starts from nothing (Hard Rule #46 lifecycle): the
     * generation itself only survives a reset that is not a connection
     * change. */
    switch (reason) {
    case Q2PX_CONTACT_RESET_CONNECT:
    case Q2PX_CONTACT_RESET_DISCONNECT:
    case Q2PX_CONTACT_RESET_INIT:
        core->connection_generation = 0;
        break;
    default:
        core->connection_generation = generation;
        break;
    }
}

void q2px_contact_core_configure(q2px_contact_core_t *core,
                                 const q2px_contact_config_t *cfg)
{
    if (!core || !cfg)
        return;
    core->cfg = *cfg;
    core->cfg_valid = true;
    if (!core->next_record_id)
        core->next_record_id = 1;
    /* A connection-generation change invalidates every in-flight identity. */
    if (cfg->connection_generation != core->connection_generation) {
        uint32_t next = cfg->connection_generation;
        q2px_contact_core_reset(core, Q2PX_CONTACT_RESET_CONNECT);
        core->connection_generation = next;
        core->cfg = *cfg;
        core->cfg_valid = true;
    }
}

void q2px_contact_core_set_own_blood_fn(q2px_contact_core_t *core,
                                        q2px_contact_own_blood_fn fn,
                                        void *user)
{
    if (!core)
        return;
    core->own_blood_fn = fn;
    core->own_blood_user = user;
}

bool q2px_contact_core_enabled(const q2px_contact_core_t *core)
{
    if (!core || !core->cfg_valid)
        return false;
    /* The layer is a CHILD of the AVFX master.  Both gates are required, so
     * cl_avfx 0 is a strict zero-work contract (Hard Rule #18, TZ 2). */
    return core->cfg.master_avfx && core->cfg.layer;
}

/* ------------------------------------------------------------------ */
/* Records.                                                            */
/* ------------------------------------------------------------------ */

static bool key_equal(const q2px_predicted_contact_key_t *a,
                      const q2px_predicted_contact_key_t *b)
{
    return a->connection_generation == b->connection_generation
        && a->command_number        == b->command_number
        && a->shot_sequence         == b->shot_sequence
        && a->subimpact             == b->subimpact
        && a->weapon_group          == b->weapon_group;
}

static q2px_contact_record_t *
record_find_by_key(q2px_contact_core_t *core,
                   const q2px_predicted_contact_key_t *key)
{
    uint32_t i;
    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        q2px_contact_record_t *r = &core->records[i];
        if (r->state == Q2PX_CONTACT_RECORD_FREE || !r->have_key)
            continue;
        if (key_equal(&r->key, key))
            return r;
    }
    return NULL;
}

static q2px_contact_record_t *
record_find_by_id(q2px_contact_core_t *core, uint32_t id)
{
    uint32_t i;
    if (!id)
        return NULL;
    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        if (core->records[i].state != Q2PX_CONTACT_RECORD_FREE
            && core->records[i].id == id)
            return &core->records[i];
    }
    return NULL;
}

/* Deterministic eviction order: free slot, then the oldest FADING record,
 * then the oldest PROVISIONAL past its deadline, then the oldest PROVISIONAL,
 * then the oldest COMMITTED.  Immediate local hit feedback therefore outlives
 * an abandoned prediction. */
static q2px_contact_record_t *record_alloc(q2px_contact_core_t *core,
                                           uint32_t now_ms)
{
    static const q2px_contact_record_state_t order[3] = {
        Q2PX_CONTACT_RECORD_FADING,
        Q2PX_CONTACT_RECORD_PROVISIONAL,
        Q2PX_CONTACT_RECORD_COMMITTED
    };
    uint32_t i;
    int pass;

    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        if (core->records[i].state == Q2PX_CONTACT_RECORD_FREE)
            return &core->records[i];
    }

    /* Expired provisionals first, within the PROVISIONAL pass. */
    for (pass = 0; pass < 3; pass++) {
        q2px_contact_record_t *best = NULL;
        bool want_expired = (order[pass] == Q2PX_CONTACT_RECORD_PROVISIONAL);
        int sub;

        for (sub = want_expired ? 0 : 1; sub < 2; sub++) {
            for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
                q2px_contact_record_t *r = &core->records[i];
                if (r->state != order[pass])
                    continue;
                if (sub == 0 && (int32_t)(now_ms - r->deadline_ms) < 0)
                    continue;   /* first sub-pass: only already-expired ones */
                if (!best || (int32_t)(r->admit_ms - best->admit_ms) < 0
                    || (r->admit_ms == best->admit_ms && r->id < best->id))
                    best = r;
            }
            if (best) {
                core->stats.records_evicted++;
                memset(best, 0, sizeof(*best));
                return best;
            }
        }
    }
    return NULL;
}

static uint32_t record_next_id(q2px_contact_core_t *core)
{
    uint32_t id = core->next_record_id++;
    if (!core->next_record_id)
        core->next_record_id = 1;
    return id;
}

int q2px_contact_core_deadline_ms(const q2px_contact_core_t *core)
{
    int rtt, jitter, value;

    if (!core)
        return Q2PX_CONTACT_DEADLINE_MIN_MS;

    /* `effective_rtt_ms` ALREADY contains any Ping Adaptation delay: the
     * Adapter takes Network God's effective ledger value, else
     * cls.measure.ping, else 0.  Adding ping_adapt_effective_ms here would
     * count the injected delay twice (TZ 5.5.3, ledger C4). */
    rtt = clampi_(core->cfg.effective_rtt_ms, 0, Q2PX_CONTACT_DEADLINE_MAX_MS);
    jitter = clampi_(core->cfg.jitter_presentation_ms, 0,
                     Q2PX_CONTACT_DEADLINE_MAX_MS);
    value = Q2PX_CONTACT_DEADLINE_BASE_MS + rtt + jitter;
    return clampi_(value, Q2PX_CONTACT_DEADLINE_MIN_MS,
                   Q2PX_CONTACT_DEADLINE_MAX_MS);
}

/* Seed derived from the STABLE contact key alone.  A keyed contact therefore
 * gets the same seed whether the predicted admission or the server
 * confirmation arrived first, which is what makes the two orderings converge
 * to the same committed record (TZ 13). */
static uint32_t key_seed(const q2px_predicted_contact_key_t *k,
                         int entity_number, uint32_t generation)
{
    uint32_t h = 0x9E3779B9u;
    h = mix32(h ^ k->connection_generation);
    h = mix32(h ^ k->command_number);
    h = mix32(h ^ k->shot_sequence);
    h = mix32(h ^ (((uint32_t)k->subimpact << 8) | (uint32_t)k->weapon_group));
    h = mix32(h ^ (uint32_t)(entity_number + 1));
    h = mix32(h ^ generation);
    return h ? h : 1u;
}

static uint32_t fade_duration_ms(uint32_t seed)
{
    const uint32_t span = Q2PX_CONTACT_FADE_MAX_MS - Q2PX_CONTACT_FADE_MIN_MS;
    return Q2PX_CONTACT_FADE_MIN_MS + (mix32(seed ^ 0xFADEu) % (span + 1u));
}

/* ------------------------------------------------------------------ */
/* Targets.                                                            */
/* ------------------------------------------------------------------ */

static int target_cap(const q2px_contact_core_t *core)
{
    return clampi_(core->cfg.max_targets, 1, Q2PX_CONTACT_TARGET_MAX);
}

static q2px_contact_target_t *
target_find(q2px_contact_core_t *core, int entity_number, uint32_t generation)
{
    uint32_t i;
    for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
        q2px_contact_target_t *t = &core->targets[i];
        /* EVERY reader validates the full identity key: an entity number on
         * its own is a slot index and is reused (Hard Rule #46 identity). */
        if (t->used && t->entity_number == entity_number
            && t->generation == generation)
            return t;
    }
    return NULL;
}

static q2px_contact_target_t *
target_acquire(q2px_contact_core_t *core, int entity_number,
               uint32_t generation, uint32_t model_id, uint32_t now_ms)
{
    q2px_contact_target_t *t = target_find(core, entity_number, generation);
    const int cap = target_cap(core);
    int used = 0;
    uint32_t i;
    q2px_contact_target_t *victim = NULL;
    q2px_contact_target_t *slot = NULL;

    if (t)
        return t;

    for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
        if (core->targets[i].used) {
            used++;
            continue;
        }
        if (!slot && (int)i < cap)
            slot = &core->targets[i];
    }

    if (used >= cap || !slot) {
        /* Deterministic eviction: the least recently contacted target that
         * has no unreleased proven death. */
        for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
            q2px_contact_target_t *c = &core->targets[i];
            if (!c->used)
                continue;
            if (c->death_proven && !c->released)
                continue;
            if (!victim
                || (int32_t)(c->last_contact_ms - victim->last_contact_ms) < 0
                || (c->last_contact_ms == victim->last_contact_ms
                    && c->entity_number < victim->entity_number))
                victim = c;
        }
        if (!victim)
            return NULL;
        core->stats.targets_evicted++;
        memset(victim, 0, sizeof(*victim));
        slot = victim;
    }

    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->entity_number = entity_number;
    slot->generation = generation;
    slot->model_id = model_id;
    slot->first_ms = now_ms;
    slot->last_contact_ms = now_ms;
    slot->burst_start_ms = now_ms;
    slot->sustained_ms = now_ms;
    slot->was_in_pvs = true;
    return slot;
}

static void target_decay_sustained(q2px_contact_target_t *t, uint32_t now_ms)
{
    int32_t dt = (int32_t)(now_ms - t->sustained_ms);
    float k;

    if (dt <= 0) {
        t->sustained_ms = now_ms;
        return;
    }
    k = 1.0f - (float)dt / (float)Q2PX_CONTACT_SUSTAINED_DECAY_MS;
    t->sustained = clampf_(t->sustained * clampf_(k, 0.0f, 1.0f), 0.0f, 1.0f);
    t->sustained_ms = now_ms;
}

/* ------------------------------------------------------------------ */
/* Seeds.                                                              */
/* ------------------------------------------------------------------ */

uint32_t q2px_contact_core_seed(uint32_t frame, uint32_t ordinal,
                                int entity_number, uint32_t generation,
                                q2px_contact_weapon_t weapon)
{
    uint32_t h = 0x9E3779B9u;
    h = mix32(h ^ frame);
    h = mix32(h ^ (ordinal * 0x85EBCA6Bu));
    h = mix32(h ^ (uint32_t)(entity_number + 1));
    h = mix32(h ^ generation);
    h = mix32(h ^ ((uint32_t)weapon * 0xC2B2AE35u));
    return h ? h : 1u;
}

/* ------------------------------------------------------------------ */
/* Transaction.                                                        */
/* ------------------------------------------------------------------ */

void q2px_contact_core_begin_message(q2px_contact_core_t *core, uint32_t now_ms)
{
    if (!core)
        return;
    if (!q2px_contact_core_enabled(core)) {
        /* Zero work: no queue is opened, so nothing can be queued either. */
        core->msg_open = false;
        core->pending_count = 0;
        core->decision_count = 0;
        return;
    }
    core->msg_open = true;
    core->msg_now_ms = now_ms;
    core->now_ms = now_ms;
    core->msg_ordinal = 0;
    core->pending_count = 0;
    core->decision_count = 0;
    core->damage_dealt_seen = false;
    core->damage_dealt_amount = 0;
    core->actor_count = 0;
    core->stats.messages++;
}

void q2px_contact_core_set_actors(q2px_contact_core_t *core,
                                  const q2px_contact_actor_t *actors,
                                  uint32_t count)
{
    uint32_t i;
    if (!core || !q2px_contact_core_enabled(core))
        return;
    if (!actors)
        count = 0;
    if (count > Q2PX_CONTACT_ACTOR_MAX)
        count = Q2PX_CONTACT_ACTOR_MAX;
    for (i = 0; i < count; i++)
        core->actors[i] = actors[i];
    core->actor_count = count;
}

bool q2px_contact_core_queue_te(q2px_contact_core_t *core,
                                const q2px_contact_te_t *te)
{
    q2px_contact_pending_t *slot;

    if (!core || !te || !core->msg_open || !q2px_contact_core_enabled(core))
        return false;

    if (core->pending_count >= Q2PX_CONTACT_QUEUE_MAX) {
        /* Overflow preserves the stock effect for the excess and never
         * allocates (TZ 5.1). */
        core->stats.queue_overflow++;
        return false;
    }

    slot = &core->pending[core->pending_count++];
    slot->te = *te;
    slot->ordinal = core->msg_ordinal++;
    core->stats.queued++;
    return true;
}

void q2px_contact_core_note_damage_dealt(q2px_contact_core_t *core, int amount)
{
    if (!core || !core->msg_open || !q2px_contact_core_enabled(core))
        return;
    if (amount <= 0)
        return;
    core->damage_dealt_seen = true;
    /* Aggregate: the protocol carries one count for the whole message. */
    if (amount > core->damage_dealt_amount)
        core->damage_dealt_amount = amount;
}

/* ---- material policy (dispatch 2026-08-28 E) ---- */

q2px_contact_material_policy_t
q2px_contact_material_effective(const q2px_contact_material_policy_t *policy)
{
    q2px_contact_material_policy_t m;

    memset(&m, 0, sizeof(m));
    if (!policy || policy->cls <= Q2PX_CONTACT_MATERIAL_UNKNOWN
        || policy->cls >= Q2PX_CONTACT_MATERIAL_COUNT) {
        /* UNKNOWN fallback: the transient event-family response is preserved
         * (blood coefficient 1, wounds and stains allowed) because attribution
         * of an unclassified model is genuinely uncertain, but no persistent
         * corpse reservoir or release may ever be created from it. */
        m.cls = Q2PX_CONTACT_MATERIAL_UNKNOWN;
        m.blood = 1.0f;
        m.debris = 0.0f;
        m.wounds = true;
        m.stains = true;
        m.reservoir = false;
        m.release = false;
        return m;
    }

    m = *policy;
    m.blood = clampf_(m.blood, 0.0f, 1.0f);
    m.debris = clampf_(m.debris, 0.0f, 1.0f);
    if (m.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL) {
        /* The hard veto.  Not a coefficient, not a preference: a MECHANICAL
         * policy has no blood channel at all, whatever the table said. */
        m.blood = 0.0f;
        m.wounds = false;
        m.stains = false;
        m.reservoir = false;
        m.release = false;
    } else if (m.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN) {
        m.reservoir = false;
        m.release = false;
    }
    if (m.blood <= 0.0f) {
        /* Blood that cannot flow cannot pool. */
        m.reservoir = false;
    }
    return m;
}

/* ---- resolution ---- */

typedef struct {
    bool     accepted;
    bool     own_hit;      /* positively attributed to the LOCAL player */
    float    score;
    bool     have_actor;
    int      actor_index;
    float    actor_distance;
    q2px_contact_weapon_t weapon;
} resolve_result_t;

static void resolve_one(q2px_contact_core_t *core,
                        const q2px_contact_te_t *te,
                        resolve_result_t *out)
{
    const q2px_contact_local_source_t *src = &te->local;
    float score = 0.0f;
    int best_actor = -1;
    float best_dist = 0.0f;
    uint32_t i;

    memset(out, 0, sizeof(*out));
    out->weapon = Q2PX_CW_GENERIC;

    /* The local player bleeding from RECEIVED damage never enters Player
     * Contact state.  This is the accepted own-hit classifier's verdict, not a
     * second heuristic (TZ 5.2.5, 2).  The verdict is asked for HERE, at
     * resolution time, because it only becomes reliable once the whole outer
     * message has supplied its health and origin evidence. */
    if (te->own_blood
        || (core->own_blood_fn
            && core->own_blood_fn(te->pos, core->own_blood_user))) {
        /* Positively attributed to the local player: never an enhanced
         * contact.  What happens to its STOCK visual is decided once for the
         * whole transaction in end_message (hidden, coalesced or the one
         * bounded replay) - never here, never per pellet. */
        out->own_hit = true;
        core->stats.own_blood_rejected++;
        if (!te->server_confirmed || te->local.resolver_match
            || !core->cfg.own_blood_allowed
            || !q2px_contact_source_allowed(&core->cfg, false))
            return;
    }

    if (src->resolver_match) {
        score += Q2PX_CONTACT_SCORE_RESOLVER;
        out->weapon = (src->weapon >= 0 && src->weapon < Q2PX_CW_COUNT)
                    ? src->weapon : Q2PX_CW_GENERIC;
    }
    if (core->damage_dealt_seen)
        score += Q2PX_CONTACT_SCORE_DAMAGE_DEALT;

    /* Target selection: nearest surface distance, then lowest entity number. */
    for (i = 0; i < core->actor_count; i++) {
        const q2px_contact_actor_t *a = &core->actors[i];
        float d;
        if (a->is_local_player && !out->own_hit)
            continue;
        if (!box_contains_expanded(a->mins, a->maxs, te->pos,
                                   Q2PX_CONTACT_BOUNDS_EXPAND_WU))
            continue;
        d = box_surface_distance(a->mins, a->maxs, te->pos);
        if (best_actor < 0 || d < best_dist
            || (d == best_dist
                && a->entity_number < core->actors[best_actor].entity_number)) {
            best_actor = (int)i;
            best_dist = d;
        }
    }
    if (best_actor >= 0) {
        score += Q2PX_CONTACT_SCORE_ACTOR_BOUNDS;
        out->have_actor = true;
        out->actor_index = best_actor;
        out->actor_distance = best_dist;
    }

    if (src->resolver_match && src->have_start) {
        if (ray_distance(src->start, src->forward, te->pos)
            <= Q2PX_CONTACT_PATH_TOLERANCE_WU)
            score += Q2PX_CONTACT_SCORE_PATH_AGREE;
    }

    out->score = clampf_(score, 0.0f, 1.0f);
    /* Local prediction keeps its existing confidence contract. A decoded
     * server blood event needs no proof that WE fired: this also covers demo
     * playback and remote-vs-remote combat. Never invent a shooter/damage/key. */
    out->accepted = (out->score >= Q2PX_CONTACT_SCORE_THRESHOLD)
                 && (src->resolver_match || core->damage_dealt_seen)
                 && q2px_contact_source_allowed(&core->cfg, true);
    if (!out->accepted && te->server_confirmed && !src->resolver_match
        && q2px_contact_source_allowed(&core->cfg, false)) {
        out->accepted = true;
        out->weapon = te->server_weapon >= 0 && te->server_weapon < Q2PX_CW_COUNT
                    ? te->server_weapon : Q2PX_CW_GENERIC;
    }
}

static int accept_budget(const q2px_contact_core_t *core)
{
    switch (clampi_(core->cfg.quality, 0, 3)) {
    case 0:  return Q2PX_CONTACT_ACCEPT_LOW;
    case 1:  return Q2PX_CONTACT_ACCEPT_BASIC;
    case 2:  return Q2PX_CONTACT_ACCEPT_HIGH;
    default: return Q2PX_CONTACT_ACCEPT_EXTRA;
    }
}

/* Canonical order for accumulation and seeding.  Deliberately independent of
 * ARRIVAL order so a reordered same-message batch resolves identically
 * (TZ 13, "reordered same-message events resolve identically"). */
static int canonical_less(const q2px_contact_core_t *core,
                          const resolve_result_t *ra, uint32_t ia,
                          const resolve_result_t *rb, uint32_t ib)
{
    const q2px_contact_te_t *a = &core->pending[ia].te;
    const q2px_contact_te_t *b = &core->pending[ib].te;
    int ea = ra->have_actor ? core->actors[ra->actor_index].entity_number : -1;
    int eb = rb->have_actor ? core->actors[rb->actor_index].entity_number : -1;
    int k;

    if (ea != eb)
        return ea < eb;
    if (ra->weapon != rb->weapon)
        return ra->weapon < rb->weapon;
    if (a->kind != b->kind)
        return a->kind < b->kind;
    for (k = 0; k < 3; k++) {
        int32_t qa = (int32_t)(a->pos[k] * 8.0f);
        int32_t qb = (int32_t)(b->pos[k] * 8.0f);
        if (qa != qb)
            return qa < qb;
    }
    for (k = 0; k < 3; k++) {
        int32_t qa = (int32_t)(a->dir[k] * 64.0f);
        int32_t qb = (int32_t)(b->dir[k] * 64.0f);
        if (qa != qb)
            return qa < qb;
    }
    return 0;
}

/* Canonical order among the OWN-HIT events of one transaction, used to pick
 * the single stock replay that survives coalescing.  Independent of arrival
 * order for the same reason canonical_less is: a reordered pellet batch must
 * replay the same pellet.  The lighter stock visual wins first (TE_BLOOD
 * before TE_MOREBLOOD), then the quantised position and direction, then the
 * ordinal as the final tie-break so the answer is total. */
static int own_hit_less(const q2px_contact_core_t *core, uint32_t ia,
                        uint32_t ib)
{
    const q2px_contact_te_t *a = &core->pending[ia].te;
    const q2px_contact_te_t *b = &core->pending[ib].te;
    int k;

    if (a->kind != b->kind)
        return a->kind < b->kind;
    for (k = 0; k < 3; k++) {
        int32_t qa = (int32_t)(a->pos[k] * 8.0f);
        int32_t qb = (int32_t)(b->pos[k] * 8.0f);
        if (qa != qb)
            return qa < qb;
    }
    for (k = 0; k < 3; k++) {
        int32_t qa = (int32_t)(a->dir[k] * 64.0f);
        int32_t qb = (int32_t)(b->dir[k] * 64.0f);
        if (qa != qb)
            return qa < qb;
    }
    return core->pending[ia].ordinal < core->pending[ib].ordinal;
}

/* The ONE way a decision becomes "emit nothing".  A suppression is never a
 * pass-through: PASS_STOCK replays the original stock visual and this must
 * not (PO dispatch 2026-08-28 D). */
static void decision_suppress(q2px_contact_decision_t *dec,
                              q2px_contact_suppress_reason_t reason)
{
    dec->policy = Q2PX_CONTACT_SUPPRESS_ALL;
    dec->suppress_reason = reason;
}

uint32_t q2px_contact_core_pending_count(const q2px_contact_core_t *core)
{
    return core ? core->pending_count : 0;
}

const float *q2px_contact_core_pending_pos(const q2px_contact_core_t *core,
                                           uint32_t index)
{
    if (!core || index >= core->pending_count)
        return NULL;
    return core->pending[index].te.pos;
}

void q2px_contact_core_set_pending_local(q2px_contact_core_t *core,
                                         uint32_t index,
                                         const q2px_contact_local_source_t *src)
{
    if (!core || !src || index >= core->pending_count || !core->msg_open)
        return;
    core->pending[index].te.local = *src;
}

void q2px_contact_core_set_server_weapon(q2px_contact_core_t *core,
                                         uint32_t index,
                                         q2px_contact_weapon_t weapon)
{
    if (core && core->msg_open && index < core->pending_count)
        core->pending[index].te.server_weapon = weapon;
}

void q2px_contact_core_end_message(q2px_contact_core_t *core)
{
    resolve_result_t results[Q2PX_CONTACT_QUEUE_MAX];
    uint32_t rank[Q2PX_CONTACT_QUEUE_MAX];
    uint32_t accepted_index[Q2PX_CONTACT_QUEUE_MAX];
    uint32_t accepted_count = 0;
    uint32_t damage_count = 0;
    uint32_t i, j;
    int budget;
    int own_rep = -1;
    float share = 0.0f;

    if (!core)
        return;
    if (!core->msg_open || !q2px_contact_core_enabled(core)) {
        core->msg_open = false;
        core->pending_count = 0;
        core->decision_count = 0;
        return;
    }

    core->decision_count = 0;
    core->release_count = 0;

    for (i = 0; i < core->pending_count; i++) {
        resolve_one(core, &core->pending[i].te, &results[i]);
        if (results[i].accepted)
            accepted_index[accepted_count++] = i;
    }

    /* Own-hit coalescing: the local player's own hits are bound to at most
     * ONE stock replay per transaction, so shotgun / pellet delivery cannot
     * multiply the stock burst into a crowd.  The representative is chosen
     * canonically, never by arrival order. */
    for (i = 0; i < core->pending_count; i++) {
        if (!results[i].own_hit)
            continue;
        if (own_rep < 0 || own_hit_less(core, i, (uint32_t)own_rep))
            own_rep = (int)i;
    }
    /* Opt-in monster/remote hits may enhance the viewed player's blood too,
     * but never turn a shotgun packet into dozens of own-view blood bursts. */
    accepted_count = 0;
    for (i = 0; i < core->pending_count; i++) {
        if (results[i].own_hit && (int)i != own_rep)
            results[i].accepted = false;
        if (results[i].accepted)
            accepted_index[accepted_count++] = i;
    }

    /* Clamp the whole transaction BEFORE any record is spawned. */
    budget = accept_budget(core);
    if ((int)accepted_count > budget) {
        core->stats.transaction_clamped += accepted_count - (uint32_t)budget;
        for (i = (uint32_t)budget; i < accepted_count; i++)
            results[accepted_index[i]].accepted = false;
        accepted_count = (uint32_t)budget;
    }

    /* Canonical rank over the accepted set (insertion sort, <= 64 items). */
    for (i = 0; i < accepted_count; i++)
        rank[i] = accepted_index[i];
    for (i = 1; i < accepted_count; i++) {
        uint32_t key = rank[i];
        j = i;
        while (j > 0 && canonical_less(core, &results[key], key,
                                       &results[rank[j - 1]], rank[j - 1])) {
            rank[j] = rank[j - 1];
            j--;
        }
        rank[j] = key;
    }

    for (i = 0; i < accepted_count; i++) {
        if (core->pending[rank[i]].te.local.resolver_match)
            damage_count++;
    }
    if (core->damage_dealt_seen && damage_count > 0) {
        float total = (float)clampi_(core->damage_dealt_amount,
                                     Q2PX_CONTACT_DAMAGE_MIN,
                                     Q2PX_CONTACT_DAMAGE_MAX);
        share = total / (float)damage_count;
        if (share < 1.0f)
            share = 1.0f;
    }

    /* Walk the accepted events in CANONICAL order so accumulation, seeds and
     * ledger ids do not depend on packet ordering. */
    for (i = 0; i < accepted_count; i++) {
        const uint32_t pi = rank[i];
        const q2px_contact_te_t *te = &core->pending[pi].te;
        const resolve_result_t *res = &results[pi];
        const q2px_contact_weapon_profile_t *prof =
            q2px_contact_weapon_profile(res->weapon);
        const q2px_contact_actor_t *actor =
            res->have_actor ? &core->actors[res->actor_index] : NULL;
        q2px_contact_decision_t *dec;
        q2px_contact_record_t *rec = NULL;
        q2px_contact_target_t *target = NULL;
        bool weapon_enabled = core->cfg.weapon_enable[res->weapon];
        bool vaporize = core->cfg.weapon_vaporize[res->weapon]
                     && core->cfg.vaporize;
        bool blood_family = core->cfg.blood;
        /* ONE material policy for this event, resolved from the bound actor.
         * MECHANICAL vetoes every blood channel here, before any budget,
         * reservoir or evidence is touched (dispatch 2026-08-28 E). */
        const q2px_contact_material_policy_t mat =
            q2px_contact_material_effective(actor ? &actor->material : NULL);
        const bool mechanical =
            mat.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL;
        float proxy;
        bool record_is_new = true;
        bool reanchor = false;
        uint32_t seed;

        if (!weapon_enabled) {
            results[pi].accepted = false;
            continue;
        }

        /* A confidently local contact whose BLOOD family the user switched off
         * still has a non-blood contribution when vaporization is enabled.
         * That is the one proven AUGMENT_STOCK case: the stock flesh feedback
         * is intentionally preserved while the layer adds only its own
         * non-duplicating visual (TZ 5.3, 6.5).  A MECHANICAL actor never
         * falls back to the stock flesh visual: its veto decision is issued
         * regardless of the blood family switch. */
        if (!blood_family && !vaporize && !mechanical) {
            results[pi].accepted = false;
            continue;
        }

        seed = q2px_contact_core_seed(core->msg_now_ms, i,
                                      actor ? actor->entity_number : -1,
                                      actor ? actor->generation : 0u,
                                      res->weapon);

        proxy = core->damage_dealt_seen && te->local.resolver_match
              ? share : prof->nominal_damage;
        proxy = clampf_(proxy, (float)Q2PX_CONTACT_DAMAGE_MIN,
                        (float)Q2PX_CONTACT_DAMAGE_MAX);

        /* ---- ledger: exactly one committed persistent contact per key ---- */
        if (te->have_prediction
            && te->prediction_resolution == Q2PX_PREDICTION_MATCHED_PREDICTED) {
            rec = record_find_by_key(core, &te->prediction_key);
            if (rec && rec->state == Q2PX_CONTACT_RECORD_PROVISIONAL) {
                float move = vec_dist(rec->pos, te->pos);
                bool same_actor = (rec->have_actor == (actor != NULL))
                    && (!actor || (rec->actor_entity == actor->entity_number
                                   && rec->actor_generation == actor->generation));
                if (move <= Q2PX_CONTACT_REANCHOR_WU && same_actor) {
                    /* Upgrade the SAME record in place: seed, admit time and
                     * therefore visual continuity are retained. */
                    vec_copy(rec->pos, rec->reanchor_from);
                    rec->reanchor_active = move > 0.0f;
                    rec->reanchor_end_ms = core->msg_now_ms
                                         + Q2PX_CONTACT_REANCHOR_MS;
                    vec_copy(te->pos, rec->pos);
                    vec_copy(te->dir, rec->dir);
                    rec->state = Q2PX_CONTACT_RECORD_COMMITTED;
                    record_is_new = false;
                    reanchor = rec->reanchor_active;
                    seed = rec->seed;
                    core->stats.provisional_committed++;
                    if (reanchor)
                        core->stats.provisional_reanchored++;
                } else {
                    /* Larger or cross-receiver mismatch: fade the provisional
                     * and create ONE authoritative committed record.  A decal
                     * is never dragged through geometry. */
                    rec->state = Q2PX_CONTACT_RECORD_FADING;
                    rec->fade_end_ms = core->msg_now_ms
                                     + fade_duration_ms(rec->seed);
                    rec->have_key = false;
                    core->stats.provisional_rejected++;
                    rec = NULL;
                }
            } else if (rec && rec->state == Q2PX_CONTACT_RECORD_COMMITTED) {
                /* The same key already committed once.  No second persistent
                 * contact, no second budget or damage charge. */
                core->stats.duplicate_commit_blocked++;
                record_is_new = false;
                reanchor = false;
                seed = rec->seed;
            } else {
                rec = NULL;
            }
        }

        if (!rec) {
            rec = record_alloc(core, core->msg_now_ms);
            if (!rec) {
                results[pi].accepted = false;
                continue;
            }
            memset(rec, 0, sizeof(*rec));
            rec->state = Q2PX_CONTACT_RECORD_COMMITTED;
            rec->id = record_next_id(core);
            rec->admit_ms = core->msg_now_ms;
            rec->deadline_ms = core->msg_now_ms
                             + (uint32_t)q2px_contact_core_deadline_ms(core);
            rec->seed = seed;
            rec->weapon = res->weapon;
            rec->flesh = true;
            vec_copy(te->pos, rec->pos);
            vec_copy(te->dir, rec->dir);
            if (actor) {
                rec->have_actor = true;
                rec->actor_entity = actor->entity_number;
                rec->actor_generation = actor->generation;
            }
            if (te->have_prediction
                && te->prediction_resolution
                   == Q2PX_PREDICTION_MATCHED_SERVER_ONLY) {
                rec->key = te->prediction_key;
                rec->have_key = true;
                rec->seed = key_seed(&rec->key,
                                     rec->have_actor ? rec->actor_entity : -1,
                                     rec->actor_generation);
                seed = rec->seed;
                core->stats.server_only_committed++;
            }
            record_is_new = true;
        }

        /* ---- exactly-once budget / damage charge ---- */
        if (actor) {
            target = target_acquire(core, actor->entity_number,
                                    actor->generation, actor->model_id,
                                    core->msg_now_ms);
        }
        if (target && !rec->charged) {
            float coeff = clampf_(
                core->cfg.weapon_corpse_blood[res->weapon], 0.0f, 4.0f);

            /* The target carries the policy of the actor that created it, so
             * death inference and corpse release consult the same decision. */
            target->material = mat;

            if ((int32_t)(core->msg_now_ms - target->burst_start_ms)
                > (int32_t)Q2PX_CONTACT_BURST_WINDOW_MS) {
                target->burst_start_ms = core->msg_now_ms;
                target->burst_damage = 0.0f;
            }
            target->burst_damage += proxy;
            target->last_contact_ms = core->msg_now_ms;
            target->last_weapon = res->weapon;
            if (mat.wounds)
                target->wound_count++;

            target_decay_sustained(target, core->msg_now_ms);
            if (prof->automatic)
                target->sustained = clampf_(
                    target->sustained + Q2PX_CONTACT_SUSTAINED_GAIN,
                    0.0f, 1.0f);

            /* Confirmed events only: a provisional never charges the
             * reservoir, and its later confirmation charges it once.  The
             * material policy scales the charge (MIXED) or forbids it
             * outright (MECHANICAL, UNKNOWN). */
            if (mat.reservoir) {
                target->reservoir += proxy * coeff * mat.blood
                                   * clampf_(core->cfg.corpse_flow, 0.0f, 3.0f);
            } else {
                core->stats.material_reservoir_denied++;
            }
            if (coeff > target->strongest_corpse_coeff) {
                target->strongest_corpse_coeff = coeff;
                target->strongest_weapon = res->weapon;
            }
            if (vaporize && !mechanical)
                target->vaporized = true;
            /* TE_MOREBLOOD is gib EVIDENCE only for an actor that can gib
             * into flesh; it can never override the MECHANICAL veto. */
            if (te->kind == Q2PX_CONTACT_TE_MOREBLOOD && !mechanical)
                target->ev_gib = true;
        }
        if (!rec->charged) {
            rec->charged = true;
            rec->damage_proxy = proxy;
        }

        dec = &core->decisions[core->decision_count++];
        memset(dec, 0, sizeof(*dec));
        dec->ordinal = core->pending[pi].ordinal;
        if (mechanical)
            dec->policy = Q2PX_CONTACT_VETO_BLOOD;
        else
            dec->policy = blood_family ? Q2PX_CONTACT_REPLACE_STOCK
                                       : Q2PX_CONTACT_AUGMENT_STOCK;
        dec->weapon = res->weapon;
        dec->confidence = res->score;
        vec_copy(te->pos, dec->pos);
        vec_copy(te->dir, dec->dir);
        dec->have_actor = res->have_actor;
        if (actor) {
            dec->actor_entity = actor->entity_number;
            dec->actor_generation = actor->generation;
        }
        dec->damage_proxy = proxy;
        dec->sustained = target ? target->sustained : 0.0f;
        dec->vaporize = vaporize && !mechanical;
        dec->gib_evidence = (te->kind == Q2PX_CONTACT_TE_MOREBLOOD)
                         && !mechanical;
        dec->seed = seed;
        dec->record_id = rec->id;
        dec->record_is_new = record_is_new;
        dec->reanchor = reanchor;
        dec->material = mat;
        /* Exactly once: the bounded non-blood response rides the ledger
         * record, so a confirmation of an already presented record never
         * fires it again. */
        dec->mechanical_response = mechanical && mat.debris > 0.0f
                                && record_is_new;

        if (dec->policy == Q2PX_CONTACT_VETO_BLOOD) {
            core->stats.material_blood_vetoed++;
            if (te->kind == Q2PX_CONTACT_TE_MOREBLOOD)
                core->stats.material_gib_vetoed++;
        } else if (dec->policy == Q2PX_CONTACT_REPLACE_STOCK) {
            core->stats.resolved_replace++;
        } else {
            core->stats.resolved_augment++;
        }
    }

    /* Everything not accepted keeps the stock effect, reported in the caller's
     * original queue order so the Adapter can pair a decision with its TE.
     * The one exception is the local player's own hit: hidden entirely when
     * own blood is off, and bounded to the single canonical replay when it is
     * on.  Foreign or genuinely unattributed events keep exactly one stock
     * fallback each, exactly as before. */
    for (i = 0; i < core->pending_count; i++) {
        q2px_contact_decision_t *dec;
        if (results[i].accepted)
            continue;
        dec = &core->decisions[core->decision_count++];
        memset(dec, 0, sizeof(*dec));
        dec->ordinal = core->pending[i].ordinal;
        dec->weapon = results[i].weapon;
        dec->confidence = results[i].score;
        vec_copy(core->pending[i].te.pos, dec->pos);
        vec_copy(core->pending[i].te.dir, dec->dir);
        /* The Adapter replays the ORIGINAL stock visual, and the two flesh
         * temp entities have different stock effects, so the kind must
         * survive the pass-through. */
        dec->gib_evidence =
            core->pending[i].te.kind == Q2PX_CONTACT_TE_MOREBLOOD;
        if (results[i].own_hit) {
            dec->own_hit = true;
            if (!core->cfg.own_blood_allowed) {
                decision_suppress(dec, Q2PX_CONTACT_SUPPRESS_OWN_HIT_HIDDEN);
                core->stats.own_hit_suppressed++;
                core->stats.resolved_suppress++;
                continue;
            }
            if ((int)i != own_rep) {
                decision_suppress(dec, Q2PX_CONTACT_SUPPRESS_OWN_HIT_COALESCED);
                core->stats.own_hit_coalesced++;
                core->stats.resolved_suppress++;
                continue;
            }
            core->stats.own_hit_replayed++;
        }
        dec->policy = Q2PX_CONTACT_PASS_STOCK;
        core->stats.resolved_pass++;
    }

    /* Sort the whole decision list by the caller's ordinal. */
    for (i = 1; i < core->decision_count; i++) {
        q2px_contact_decision_t tmp = core->decisions[i];
        j = i;
        while (j > 0 && core->decisions[j - 1].ordinal > tmp.ordinal) {
            core->decisions[j] = core->decisions[j - 1];
            j--;
        }
        core->decisions[j] = tmp;
    }

    core->msg_open = false;
    core->pending_count = 0;
}

uint32_t q2px_contact_core_decision_count(const q2px_contact_core_t *core)
{
    return core ? core->decision_count : 0;
}

const q2px_contact_decision_t *
q2px_contact_core_decision(const q2px_contact_core_t *core, uint32_t index)
{
    if (!core || index >= core->decision_count)
        return NULL;
    return &core->decisions[index];
}

/* ------------------------------------------------------------------ */
/* Prediction.                                                         */
/* ------------------------------------------------------------------ */

uint32_t q2px_contact_core_note_predicted(q2px_contact_core_t *core,
                                          const q2px_predicted_contact_t *event,
                                          uint32_t now_ms)
{
    q2px_contact_record_t *rec;

    if (!core || !event || !q2px_contact_core_enabled(core))
        return 0;

    /* A closed adaptive prediction gate stops NEW provisional admissions.  It
     * never hard-clears in-flight records: those drain and reconcile
     * normally, and the server-confirmed path stays complete (TZ 5.5.2). */
    if (!core->cfg.prediction_gate_open
        || core->cfg.mode == Q2PX_CONTACT_DEMO
        || !q2px_contact_source_allowed(&core->cfg, true))
        return 0;

    /* An event whose key belongs to another connection generation is not
     * ours (Hard Rule #46 identity). */
    if (event->key.connection_generation != core->connection_generation) {
        core->stats.identity_rejected++;
        return 0;
    }

    rec = record_find_by_key(core, &event->key);
    if (rec) {
        /* One stable key admits at most one record. */
        core->stats.duplicate_commit_blocked++;
        return rec->id;
    }

    rec = record_alloc(core, now_ms);
    if (!rec)
        return 0;

    memset(rec, 0, sizeof(*rec));
    rec->state = Q2PX_CONTACT_RECORD_PROVISIONAL;
    rec->id = record_next_id(core);
    rec->key = event->key;
    rec->have_key = true;
    rec->admit_ms = event->admit_ms ? event->admit_ms : now_ms;
    /* Captured AT ADMISSION: a later Ping Adaptation / Network God transition
     * changes deadlines only for NEW records (TZ 5.5.3). */
    rec->deadline_ms = rec->admit_ms
                     + (uint32_t)q2px_contact_core_deadline_ms(core);
    rec->flesh = event->flesh;
    vec_copy(event->pos, rec->pos);
    vec_copy(event->dir, rec->dir);
    rec->weapon = (q2px_contact_weapon_t)clampi_(event->key.weapon_group, 0,
                                                 Q2PX_CW_COUNT - 1);
    if (event->have_actor) {
        rec->have_actor = true;
        rec->actor_entity = event->actor_entity;
        rec->actor_generation = event->actor_generation;
    }
    rec->seed = key_seed(&rec->key,
                         rec->have_actor ? rec->actor_entity : -1,
                         rec->actor_generation);
    /* Provisional records never charge the reservoir or the damage proxy. */
    rec->charged = false;

    core->stats.provisional_admitted++;
    core->now_ms = now_ms;
    return rec->id;
}

uint32_t q2px_contact_core_note_resolution(
    q2px_contact_core_t *core,
    const q2px_predicted_contact_key_t *key,
    q2px_prediction_resolution_t resolution,
    const q2px_contact_confirmation_t *confirmation,
    uint32_t now_ms)
{
    q2px_contact_record_t *rec;

    if (!core || !key || !q2px_contact_core_enabled(core))
        return 0;

    core->now_ms = now_ms;
    rec = record_find_by_key(core, key);

    switch (resolution) {
    case Q2PX_PREDICTION_REJECTED:
        if (!rec || rec->state != Q2PX_CONTACT_RECORD_PROVISIONAL)
            return 0;
        rec->state = Q2PX_CONTACT_RECORD_FADING;
        rec->fade_end_ms = now_ms + fade_duration_ms(rec->seed);
        rec->have_key = false;      /* the key is released, not reusable state */
        core->stats.provisional_rejected++;
        return rec->id;

    case Q2PX_PREDICTION_MATCHED_PREDICTED:
        if (!rec)
            return 0;
        if (rec->state == Q2PX_CONTACT_RECORD_COMMITTED) {
            core->stats.duplicate_commit_blocked++;
            return rec->id;
        }
        if (rec->state != Q2PX_CONTACT_RECORD_PROVISIONAL)
            return 0;
        if (confirmation) {
            float move = vec_dist(rec->pos, confirmation->pos);
            bool same_actor = (rec->have_actor == confirmation->have_actor)
                && (!confirmation->have_actor
                    || (rec->actor_entity == confirmation->actor_entity
                        && rec->actor_generation == confirmation->actor_generation));
            if (move > Q2PX_CONTACT_REANCHOR_WU || !same_actor) {
                rec->state = Q2PX_CONTACT_RECORD_FADING;
                rec->fade_end_ms = now_ms + fade_duration_ms(rec->seed);
                rec->have_key = false;
                core->stats.provisional_rejected++;
                return rec->id;
            }
            vec_copy(rec->pos, rec->reanchor_from);
            rec->reanchor_active = move > 0.0f;
            rec->reanchor_end_ms = now_ms + Q2PX_CONTACT_REANCHOR_MS;
            vec_copy(confirmation->pos, rec->pos);
            vec_copy(confirmation->dir, rec->dir);
            if (rec->reanchor_active)
                core->stats.provisional_reanchored++;
        }
        rec->state = Q2PX_CONTACT_RECORD_COMMITTED;
        core->stats.provisional_committed++;
        return rec->id;

    case Q2PX_PREDICTION_MATCHED_SERVER_ONLY:
        if (rec) {
            if (rec->state == Q2PX_CONTACT_RECORD_COMMITTED) {
                core->stats.duplicate_commit_blocked++;
                return rec->id;
            }
            rec->state = Q2PX_CONTACT_RECORD_COMMITTED;
            core->stats.provisional_committed++;
            return rec->id;
        }
        rec = record_alloc(core, now_ms);
        if (!rec)
            return 0;
        memset(rec, 0, sizeof(*rec));
        rec->state = Q2PX_CONTACT_RECORD_COMMITTED;
        rec->id = record_next_id(core);
        rec->key = *key;
        rec->have_key = true;
        rec->admit_ms = now_ms;
        rec->deadline_ms = now_ms
                         + (uint32_t)q2px_contact_core_deadline_ms(core);
        rec->weapon = (q2px_contact_weapon_t)clampi_(key->weapon_group, 0,
                                                     Q2PX_CW_COUNT - 1);
        if (confirmation) {
            vec_copy(confirmation->pos, rec->pos);
            vec_copy(confirmation->dir, rec->dir);
            if (confirmation->have_actor) {
                rec->have_actor = true;
                rec->actor_entity = confirmation->actor_entity;
                rec->actor_generation = confirmation->actor_generation;
            }
        }
        rec->seed = key_seed(key, rec->have_actor ? rec->actor_entity : -1,
                             rec->actor_generation);
        core->stats.server_only_committed++;
        return rec->id;

    case Q2PX_PREDICTION_UNMATCHED:
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Lifecycle tick.                                                     */
/* ------------------------------------------------------------------ */

static void release_corpse(q2px_contact_core_t *core,
                           q2px_contact_target_t *t, uint32_t now_ms)
{
    q2px_contact_corpse_release_t *rel;

    if (t->released)
        return;
    /* The material policy is consulted HERE as well as at contact time: a
     * MECHANICAL or UNKNOWN target, or any policy without `release`, proves
     * its death like any other but never becomes a corpse release.  The
     * denial LATCHES (released = true) so the target drains normally and can
     * never be re-examined into a pool later (dispatch 2026-08-28 E). */
    {
        const q2px_contact_material_policy_t mat =
            q2px_contact_material_effective(&t->material);
        if (mat.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL || !mat.release) {
            t->released = true;
            core->stats.material_release_denied++;
            return;
        }
    }
    if (core->release_count >= Q2PX_CONTACT_TARGET_MAX)
        return;
    if (!core->cfg.blood_corpse && !t->vaporized)
        return;

    rel = &core->releases[core->release_count++];
    memset(rel, 0, sizeof(*rel));
    rel->actor_entity = t->entity_number;
    rel->actor_generation = t->generation;
    vec_copy(t->last_origin, rel->origin);
    /* Vaporization is additive.  The per-weapon corpse coefficient already
     * decided how much blood entered this reservoir (Factory BFG contributes
     * zero), so the vapor flag must never erase another configured family. */
    rel->reservoir = t->reservoir;
    rel->weapon = t->strongest_weapon;
    rel->vaporize = t->vaporized;
    rel->material = q2px_contact_material_effective(&t->material);
    rel->seed = q2px_contact_core_seed(now_ms, 0xC02E5Eu, t->entity_number,
                                       t->generation, t->strongest_weapon);
    t->released = true;
    core->stats.corpse_released++;
}

void q2px_contact_core_tick(q2px_contact_core_t *core, uint32_t now_ms)
{
    uint32_t i;

    if (!core)
        return;
    if (!q2px_contact_core_enabled(core)) {
        /* Zero work.  Not even a pool walk: the layer is off. */
        core->release_count = 0;
        return;
    }

    core->now_ms = now_ms;
    core->release_count = 0;

    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        q2px_contact_record_t *r = &core->records[i];
        switch (r->state) {
        case Q2PX_CONTACT_RECORD_PROVISIONAL:
            if ((int32_t)(now_ms - r->deadline_ms) >= 0) {
                r->state = Q2PX_CONTACT_RECORD_FADING;
                r->fade_end_ms = now_ms + fade_duration_ms(r->seed);
                r->have_key = false;
                core->stats.provisional_expired++;
            }
            break;
        case Q2PX_CONTACT_RECORD_FADING:
            if ((int32_t)(now_ms - r->fade_end_ms) >= 0)
                memset(r, 0, sizeof(*r));
            break;
        case Q2PX_CONTACT_RECORD_COMMITTED:
            if (r->reanchor_active
                && (int32_t)(now_ms - r->reanchor_end_ms) >= 0)
                r->reanchor_active = false;
            break;
        case Q2PX_CONTACT_RECORD_FREE:
        default:
            break;
        }
    }

    for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
        q2px_contact_target_t *t = &core->targets[i];
        if (!t->used)
            continue;
        target_decay_sustained(t, now_ms);
        if (t->death_proven && !t->released) {
            release_corpse(core, t, now_ms);
            continue;
        }
        if (t->released) {
            uint32_t life = core->cfg.corpse_lifetime_ms;
            if (life == 0
                || (int32_t)(now_ms - (t->last_contact_ms + life)) >= 0)
                memset(t, 0, sizeof(*t));
            continue;
        }
        /* A target that has not been touched for two corpse lifetimes and has
         * no proven death expires WITHOUT creating a phantom pool. */
        {
            uint32_t idle = core->cfg.corpse_lifetime_ms
                          ? core->cfg.corpse_lifetime_ms : 30000u;
            if ((int32_t)(now_ms - (t->last_contact_ms + idle)) >= 0) {
                if (t->reservoir > 0.0f)
                    core->stats.corpse_denied_no_death++;
                memset(t, 0, sizeof(*t));
            }
        }
    }
}

void q2px_contact_core_observe_actors(q2px_contact_core_t *core,
                                      const q2px_contact_actor_t *actors,
                                      uint32_t count, uint32_t now_ms)
{
    uint32_t i, j;

    if (!core || !q2px_contact_core_enabled(core))
        return;
    if (!actors)
        count = 0;

    core->now_ms = now_ms;

    for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
        q2px_contact_target_t *t = &core->targets[i];
        const q2px_contact_actor_t *seen = NULL;
        if (!t->used || t->released)
            continue;

        for (j = 0; j < count; j++) {
            if (actors[j].entity_number == t->entity_number
                && actors[j].generation == t->generation) {
                seen = &actors[j];
                break;
            }
        }

        if (seen) {
            /* An incompatible model identity change invalidates the target,
             * exactly like a generation change (TZ 4.3). */
            if (t->model_id && seen->model_id && t->model_id != seen->model_id) {
                core->stats.identity_rejected++;
                memset(t, 0, sizeof(*t));
                continue;
            }
            vec_copy(seen->origin, t->last_origin);
            t->was_in_pvs = true;

            /* Evidence 2 and 3: base player death frames, then a known
             * base-monster death-frame table keyed by exact model path. */
            if (!t->death_proven) {
                if (seen->base_player_model
                    && seen->frame >= Q2PX_CONTACT_PLAYER_DEATH_FRAME_FIRST
                    && seen->frame <= Q2PX_CONTACT_PLAYER_DEATH_FRAME_LAST) {
                    t->ev_death_frames = true;
                    t->death_proven = true;
                } else if (seen->have_death_frames
                           && seen->frame >= seen->death_frame_first
                           && seen->frame <= seen->death_frame_last) {
                    t->ev_death_frames = true;
                    t->death_proven = true;
                }
            }
            /* Evidence 1 already latched by a correlated gib event. */
            if (t->ev_gib)
                t->death_proven = true;
            continue;
        }

        /* Not present in this observation. */
        if (t->ev_gib) {
            t->death_proven = true;
            continue;
        }
        if (t->was_in_pvs
            && t->burst_damage + t->reservoir >= 0.0f
            && (int32_t)(now_ms - t->last_contact_ms)
               <= (int32_t)Q2PX_CONTACT_LETHAL_WINDOW_MS) {
            /* Evidence 4: disappearance IMMEDIATELY after a locally confirmed
             * lethal sequence, and only while the entity was still in the
             * received PVS.  Plain disappearance / PVS loss is never death. */
            float confirmed = t->burst_damage;
            if (confirmed >= Q2PX_CONTACT_LETHAL_DAMAGE) {
                t->ev_lethal_disappearance = true;
                t->death_proven = true;
                t->was_in_pvs = false;
                continue;
            }
        }
        t->was_in_pvs = false;
    }
}

void q2px_contact_core_invalidate_entity(q2px_contact_core_t *core,
                                         int entity_number,
                                         uint32_t old_generation)
{
    uint32_t i;
    if (!core)
        return;

    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        q2px_contact_record_t *r = &core->records[i];
        if (r->state == Q2PX_CONTACT_RECORD_FREE || !r->have_actor)
            continue;
        if (r->actor_entity == entity_number
            && r->actor_generation == old_generation) {
            memset(r, 0, sizeof(*r));
            core->stats.identity_rejected++;
        }
    }
    for (i = 0; i < Q2PX_CONTACT_TARGET_MAX; i++) {
        q2px_contact_target_t *t = &core->targets[i];
        if (!t->used)
            continue;
        if (t->entity_number == entity_number
            && t->generation == old_generation) {
            /* A reused entity slot NEVER inherits wounds or a reservoir. */
            memset(t, 0, sizeof(*t));
            core->stats.identity_rejected++;
        }
    }
}

uint32_t q2px_contact_core_release_count(const q2px_contact_core_t *core)
{
    return core ? core->release_count : 0;
}

const q2px_contact_corpse_release_t *
q2px_contact_core_release(const q2px_contact_core_t *core, uint32_t index)
{
    if (!core || index >= core->release_count)
        return NULL;
    return &core->releases[index];
}

/* ------------------------------------------------------------------ */
/* Introspection.                                                      */
/* ------------------------------------------------------------------ */

const q2px_contact_stats_t *
q2px_contact_core_stats(const q2px_contact_core_t *core)
{
    return core ? &core->stats : NULL;
}

uint32_t q2px_contact_core_record_count(const q2px_contact_core_t *core,
                                        q2px_contact_record_state_t state)
{
    uint32_t i, n = 0;
    if (!core)
        return 0;
    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++)
        if (core->records[i].state == state)
            n++;
    return n;
}

const q2px_contact_record_t *
q2px_contact_core_find_record(const q2px_contact_core_t *core, uint32_t id)
{
    return record_find_by_id((q2px_contact_core_t *)core, id);
}

const q2px_contact_target_t *
q2px_contact_core_find_target(const q2px_contact_core_t *core,
                              int entity_number, uint32_t generation)
{
    return target_find((q2px_contact_core_t *)core, entity_number, generation);
}
