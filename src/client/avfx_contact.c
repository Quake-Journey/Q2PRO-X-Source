/*
 * avfx_contact.c -- Q2PRO-X 1.6 AVFX Player Contact Effects client Adapter.
 *
 * The engine side of the layer.  It owns the transaction boundary, the
 * accepted-resolver evidence sample, the visible actor snapshot, the entity
 * identity generations, the persistent record pools, the fixed-step
 * simulation and the once-per-frame submission to the refresh Module.
 *
 * It owns NO policy: every accept/reject, confidence, damage proxy, deadline,
 * exactly-once commit and death verdict belongs to avfx_contact_core.c, and
 * every user value belongs to avfx_contact_preset.c.
 *
 * Strict zero-work contract: with `cl_avfx 0` or `cl_avfx_contact 0` nothing
 * below queues, scans, traces, ticks, simulates, submits or counts.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_contact.h"
#include "avfx_contact_material.h"
#include "avfx_contact_preset.h"
#include "avfx_stain_receiver.h"
#include "common/q2prox_liquid_reflection.h"
#include "own_hit_filter_core.h"
#include "network_god.h"
#include "ghost.h"
#include "refresh/refresh.h"
#include "system/system.h"
#include "avfx_contact_eligibility.h"

/* The engine-free eligibility contract mirrors engine constants. */
_Static_assert(Q2PX_ELIG_EF_ROTATE == EF_ROTATE, "EF_ROTATE mirror");
_Static_assert(Q2PX_ELIG_RF_GLOW == RF_GLOW, "RF_GLOW mirror");
_Static_assert(Q2PX_ELIG_MATERIAL_UNKNOWN == Q2PX_CONTACT_MATERIAL_UNKNOWN, "class mirror");
_Static_assert(Q2PX_ELIG_MATERIAL_ORGANIC == Q2PX_CONTACT_MATERIAL_ORGANIC, "class mirror");
_Static_assert(Q2PX_ELIG_MATERIAL_MECHANICAL == Q2PX_CONTACT_MATERIAL_MECHANICAL, "class mirror");
_Static_assert(Q2PX_ELIG_MATERIAL_MIXED == Q2PX_CONTACT_MATERIAL_MIXED, "class mirror");
_Static_assert(Q2PX_ELIG_MAX_ENTITIES == MAX_EDICTS, "MAX_EDICTS mirror");

#include <float.h>

/* ------------------------------------------------------------------ */
/* Pools.  Sized to the immutable hard maxima of TZ 8.3; the effective  */
/* caps come from the configuration and are always lower or equal.      */
/* ------------------------------------------------------------------ */

#define CONTACT_DROPLET_POOL   2048

/* Spray requests.  A hit never spawns more drops in one frame than the
 * frame's probe budget and CONTACT_SPRAY_BUDGET_US allow; the remainder
 * continues in the following frames (one frame = invisible) instead of
 * costing the frame - before this, one super-shotgun kill traced every drop
 * inside the message parse and the PO saw 26-34 ms frames (R41/R42). */
#define CONTACT_SPRAY_QUEUE     32
#define CONTACT_SPRAY_BUDGET_US 4000u
typedef struct {
    vec3_t origin, dir;
    q2px_contact_decision_t dec;
    int   count, next;
    float speed, mass;
    bool  vapor;
} contact_spray_req_t;
#define CONTACT_STAIN_POOL     1024
#define CONTACT_DECAL_POOL     1536
#define CONTACT_WOUND_POOL      256
#define CONTACT_VAPOR_POOL      512
#define CONTACT_DEBRIS_POOL    1024

/* Fixed simulation step (TZ 11.1). */
#define CONTACT_STEP_MS           8      /* ~120 Hz */
#define CONTACT_MAX_CATCHUP       4
/* Everything the pools hold is handed to the backend; the backend flushes its
 * batch as often as it needs to.  An earlier, smaller draw budget dropped the
 * sheets that sorted last, and which ones those were changed with the camera -
 * so walking away made whole areas of floor disappear and walking back brought
 * them straight back.  A cap on how much blood may EXIST is the user's (the
 * max_* cvars); a cap on how much of it is DRAWN is an artefact.
 *
 * The order is still nearest-first: the backend draws in submission order, and
 * near-to-far keeps that order stable while the camera moves. */
#define CONTACT_SUBMIT_STAINS_MAX CONTACT_STAIN_POOL
#define CONTACT_SUBMIT_DECALS_MAX CONTACT_DECAL_POOL
#define CONTACT_PICK_MAX          CONTACT_DECAL_POOL

/* World impacts wait for the END of the server message before they are
 * attributed.
 *
 * The stock game writes a weapon's temp entities BEFORE its muzzle flash, so a
 * mark resolved the instant its temp entity is parsed asks a fire-context ring
 * that does not yet contain the shot that caused it.  Weapons the predictor
 * owns (machinegun, chaingun) got away with it because prediction had already
 * recorded their context; every other weapon - shotgun, super shotgun, rail,
 * BFG, grenade - came out "not ours" and silently left no mark.  Deferring to
 * end of message is exactly what the flesh transaction already does. */
#define CONTACT_PENDING_MARK_MAX 48

/* Weapon damage and organic fluids deliberately share the topology resolver,
 * but not receiver precedence: shots penetrate water and leave their lasting
 * mark on the rigid BSP hit, while splashes/ripples remain owned by the
 * existing weapon-water path. */
#define CONTACT_RIGID_RECEIVER_FLAGS \
    (Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID | Q2PX_STAIN_FLAG_RIGID_SOLID)

/* A server-frame jump larger than this is a discontinuity (a demo seek),
 * not packet loss: at 10 Hz it is ten seconds of play. */
#define CONTACT_FRAME_DISCONTINUITY 100

/* One airborne drop.  Its whole flight is decided ONCE, at spawn: blood that
 * leaves a wound is a ballistic body, so it must arrive somewhere.  The old
 * shape traced only every third drop and only while a per-frame probe budget
 * lasted, which left the rest drifting in mid-air near the body and fading
 * there - liquid does not do that.  Now the landing is solved at spawn and the
 * arc is refitted to pass exactly through it, so the drop follows a real curve,
 * lands on the real surface and leaves its mark there; nothing is traced per
 * step, which is also cheaper than what it replaces. */
typedef struct {
    bool     active;
    vec3_t   pos;
    vec3_t   prev_pos;
    vec3_t   origin0;           /* launch point of the fitted arc            */
    vec3_t   vel;               /* fitted launch velocity                    */
    float    gravity;           /* the g the arc was fitted with             */
    float    size;
    int      age_ms;
    int      life_ms;
    int      flight_ms;         /* when the arc reaches its landing point    */
    uint32_t seed;
    uint8_t  satellites;        /* extra rendered droplets around this one   */
    bool     has_land;          /* a real receiver waits at the end          */
    bool     vapor;             /* BFG residue mote rather than blood        */
    float    mass;              /* drives the stain it leaves behind         */
    q2px_stain_receiver_t land; /* resolved once, consumed on arrival        */
} contact_droplet_t;

typedef enum {
    CONTACT_STAIN_KIND_SPLASH = 0,
    CONTACT_STAIN_KIND_POOL,
    CONTACT_STAIN_KIND_DRIP
} contact_stain_kind_t;

typedef struct {
    bool     active;
    q2px_stain_receiver_t rec;
    int      birth_ms;
    int      spread_ms;
    int      life_ms;
    float    alpha;
    float    scale;             /* grows while a corpse pool is fed          */
    uint32_t seed;
    uint8_t  kind;
    uint8_t  merged;            /* how many splashes fed this one sheet      */
    uint8_t  drip_count;
    vec3_t   drip[Q2PX_STAIN_DRIP_MAX_POINTS];
    int      actor_entity;      /* -1 when not corpse-bound                  */
    uint32_t actor_generation;
} contact_stain_t;

typedef struct {
    bool     active;
    q2px_stain_receiver_t rec;
    int      birth_ms;
    int      life_ms;
    float    size;
    float    alpha;
    float    roughness;
    float    obliqueness;       /* projected local damage-ray incidence     */
    uint32_t seed;
    uint8_t  style;             /* r_avfx_contact_decal_style_t              */
    uint8_t  merged;            /* spatially merged near-identical marks     */
    bool     wet;               /* receiver was water / puddle               */
    bool     underwater;        /* rigid mark below a BSP liquid surface     */
} contact_decal_t;

typedef struct {
    bool     active;
    int      entity;
    uint32_t generation;
    uint32_t model_id;
    int      birth_ms;
    int      life_ms;
    float    size;
    float    alpha;
    uint32_t seed;
    bool     anchored;
    r_avfx_mesh_anchor_t anchor;
} contact_wound_t;

typedef struct {
    bool     active;
    vec3_t   pos;
    vec3_t   vel;
    int      birth_ms;
    int      life_ms;
    float    size;
    float    alpha;
    uint32_t seed;
    uint8_t  kind;              /* r_avfx_contact_vapor_kind_t               */
} contact_vapor_t;

typedef struct {
    bool     active;
    vec3_t   pos;
    vec3_t   prev_pos;
    vec3_t   vel;
    int      birth_ms;
    int      life_ms;
    float    size;
    uint32_t seed;
} contact_debris_t;

/* ------------------------------------------------------------------ */
/* Module state.                                                       */
/* ------------------------------------------------------------------ */

static struct {
    bool                  initialized;
    q2px_contact_core_t   core;
    q2px_contact_config_t cfg;

    contact_droplet_t droplets[CONTACT_DROPLET_POOL];
    contact_spray_req_t spray[CONTACT_SPRAY_QUEUE];
    int               spray_count;
    contact_stain_t   stains[CONTACT_STAIN_POOL];
    contact_decal_t   decals[CONTACT_DECAL_POOL];
    contact_wound_t   wounds[CONTACT_WOUND_POOL];
    contact_vapor_t   vapor[CONTACT_VAPOR_POOL];
    contact_debris_t  debris[CONTACT_DEBRIS_POOL];

    int  droplet_count, stain_count, decal_count, wound_count, vapor_count,
         debris_count;

    /* Entity identity.  Q2 reuses entity slots, so a bare entity number is a
     * slot index and never an identity (Hard Rule #46). */
    uint32_t entity_generation[MAX_EDICTS];
    uint8_t  entity_material_cls[MAX_EDICTS];  /* last classified class per entity */
    int      entity_model[MAX_EDICTS];
    int      entity_serverframe[MAX_EDICTS];
    vec3_t   entity_origin[MAX_EDICTS];

    /* Fixed-step accumulator. */
    int  accum_ms;
    int  last_frame_ms;
    int  last_energy_wash_ms;
    int  last_server_frame;
    bool have_server_frame;

    /* Per-frame collision-probe budget (TZ 11.1). */
    int  probes_used;

    /* World impacts queued during the open server message. */
    struct {
        vec3_t pos;
        vec3_t dir;
        int    wsg;                 /* only meaningful when `owned` */
        bool   owned;               /* the call site already proved it */
    } pending_mark[CONTACT_PENDING_MARK_MAX];
    int  pending_mark_count;

    /* Nearest-first draw selection, rebuilt per pool per frame. */
    int   pick[CONTACT_PICK_MAX];
    float pick_dist2[CONTACT_PICK_MAX];
    int   pick_count;

    /* Stock replay bookkeeping for the current transaction. */
    bool message_open;

    /* Diagnostics.  Session-only, default 0, cost exactly zero while off. */
    cvar_t *debug;
    cvar_t *profile;
    struct {
        unsigned droplets_spawned;
        unsigned stains_spawned;
        unsigned decals_spawned;
        unsigned wounds_spawned;
        unsigned vapor_spawned;
        unsigned debris_spawned;
        unsigned probes;
        unsigned steps;
        unsigned submits;
        unsigned receiver_rejects[Q2PX_STAIN_REJECT_COUNT];
        unsigned wound_refused;     /* resolver failed / host ineligible   */
        unsigned decals_merged;
        unsigned stains_merged;
        unsigned world_impacts;
        unsigned droplets_landed;
        unsigned droplets_lost;
        unsigned mark_seen;         /* impacts the call sites offered   */
        unsigned mark_unowned;      /* the call site had no local proof */
        unsigned mark_attempts;
        unsigned mark_off;
        unsigned mark_zero_coeff;
        unsigned mark_no_surface;
        unsigned sim_us;
        unsigned submit_us;
        /* Client-side cost between two renders, ALWAYS timed: the server
         * message path (decisions + presentation, including the mesh anchor
         * scans) and the frame path (sim + submit).  PO host_speeds
         * 2026-08-28 18:49 put the freeze in `cl` (29 of 34 ms) with the
         * render clean - a class none of the refresh timers could see. */
        unsigned msg_us_frame;
        unsigned msgs_frame;
        unsigned spray_us_frame;        /* every drain this frame          */
        unsigned spray_carry_us;        /* the Frame drain of carried spray */
        unsigned spray_dropped;         /* queue overflow: oldest request  */
        unsigned probes_frame_base;
        unsigned anchor_us_frame;
        unsigned anchors_frame;
        unsigned droplets_frame_base;
        unsigned client_us_max;
        unsigned client_frames;
        unsigned cspike_total;
        struct {
            unsigned ms, total_us, msg_us, msgs, anchor_us, anchors,
                     droplets, sim_us, submit_us, live_stains,
                     spray_us, probes, queue;
        } cspikes[12];
        int      cspike_count;
        /* PO 2026-08-28 (item 3, "pools vanish after shooting a corpse"):
         * every full reset is counted by reason with its realtime, and every
         * frame whose SUBMITTED stain count collapses below half of the
         * previous submit while the live pool did not is recorded, so a
         * condump after the event names the mechanism instead of a guess. */
        unsigned resets[Q2PX_CONTACT_RESET_COUNT];
        int      last_reset_reason;
        unsigned last_reset_ms;
        unsigned last_submitted_stains;
        struct {
            unsigned ms, live, submitted, prev_submitted, picked;
        } stain_drops[8];
        int      stain_drop_count;
        /* Source counters, counted ONLY while cl_avfx_contact_profile is on:
         * which producer emitted what, so a "particle crowd" report can name
         * the source without visual guessing (PO dispatch 2026-08-28 D). */
        unsigned src_stock_replay;      /* stock visuals handed back to tent.c */
        unsigned src_stock_replay_gib;  /* ... of which TE_MOREBLOOD bursts    */
        unsigned src_own_hit_replayed;  /* ... the one bounded own-hit replay  */
        unsigned src_own_hit_suppressed;/* own hit, cl_own_blood 0: nothing    */
        unsigned src_own_hit_coalesced; /* own hit folded into the one replay  */
    } diag;
} cc;

/* ------------------------------------------------------------------ */
/* Weapon mapping.  One place, guard-checked against the accepted enum. */
/* ------------------------------------------------------------------ */

static void contact_resolve_mark(int wsg, const vec3_t pos, const vec3_t dir,
                                 bool owned, bool terminal_claim);

static q2px_contact_weapon_t contact_weapon_from_wsg(weapon_sound_group_t wsg)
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

/* ------------------------------------------------------------------ */
/* Enable gate.                                                        */
/* ------------------------------------------------------------------ */

bool CL_AVFX_Contact_Enabled(void)
{
    /* The AVFX master is checked FIRST and on its own: `cl_avfx 0` must be
     * functionally identical to a client without this layer (Hard Rule #18).
     * The global disable is part of the effective master. */
    if (!CL_AVFX_MasterEnabled())
        return false;
    return q2px_contact_core_enabled(&cc.core);
}

/* Presentation-only server evidence. It never populates the local fire ring
 * or creates a predicted shot. POV muzzle flashes in demos also belong here:
 * predicted_origin/angles are not the recorded shooter's authoritative view. */
void CL_AVFX_Contact_ObserveMuzzleFlash(int entity, int mz_weapon)
{
    weapon_sound_group_t wsg = WSG_NONE;
    vec3_t start, angles, forward;
    if (!CL_AVFX_Contact_Enabled() || entity <= 0 || entity >= MAX_EDICTS)
        return;
    if (!q2px_contact_source_allowed(&cc.cfg, false))
        return;
    if (!Q2PROX_DemoVisualActive() && entity == cl.frame.clientNum + 1)
        return;
    switch (mz_weapon) {
    case MZ_BLASTER: case MZ_BLASTER2: wsg = WSG_BLASTER; break;
    case MZ_SHOTGUN: wsg = WSG_SHOTGUN; break;
    case MZ_SSHOTGUN: wsg = WSG_SUPERSHOTGUN; break;
    case MZ_MACHINEGUN: wsg = WSG_MACHINEGUN; break;
    case MZ_CHAINGUN1: case MZ_CHAINGUN2: case MZ_CHAINGUN3:
        wsg = WSG_CHAINGUN; break;
    case MZ_HYPERBLASTER: case MZ_BLUEHYPERBLASTER:
        wsg = WSG_HYPERBLASTER; break;
    case MZ_GRENADE: wsg = WSG_GRENADELAUNCHER; break;
    case MZ_ROCKET: wsg = WSG_ROCKETLAUNCHER; break;
    case MZ_RAILGUN: wsg = WSG_RAILGUN; break;
    case MZ_BFG: case MZ_BFG2: wsg = WSG_BFG; break;
    default: return;
    }
    VectorCopy(cl_entities[entity].current.origin, start);
    VectorCopy(cl_entities[entity].current.angles, angles);
    start[2] += 22.0f;
    /* Base player models network one third of the view pitch. */
    angles[PITCH] *= 3.0f;
    AngleVectors(angles, forward, NULL, NULL);
    CL_RecordServerContactCtx(wsg, start, forward);
}

void CL_AVFX_Contact_ObserveMonsterFire(int kind, const vec3_t start,
                                       const vec3_t forward)
{
    weapon_sound_group_t wsg;
    if (!CL_AVFX_Contact_Enabled()
        || !q2px_contact_source_allowed(&cc.cfg, false)
        || cc.cfg.mode == Q2PX_CONTACT_LIVE_MP)
        return;
    switch (kind) {
    case MFLASH_MACHN: wsg = WSG_MACHINEGUN; break;
    case MFLASH_SHOTG: wsg = WSG_SHOTGUN; break;
    case MFLASH_BLAST: wsg = WSG_BLASTER; break;
    case MFLASH_ROCKET: wsg = WSG_ROCKETLAUNCHER; break;
    case MFLASH_LAUNCH: wsg = WSG_GRENADELAUNCHER; break;
    case MFLASH_RAIL: wsg = WSG_RAILGUN; break;
    case MFLASH_BFG: wsg = WSG_BFG; break;
    default: return; /* non-base weapons use generic server blood */
    }
    CL_RecordServerContactCtx(wsg, start, forward);
}

/* The Performance & Budget HUD asks for the Player Contact row here.
 * `requested` is the master (is the layer asked for at all), but the row
 * only reports ACTIVE while records are genuinely live, and the value is
 * the live record count over the real pool - the same numbers
 * `avfx_contact_info` prints, from the same core. */
void CL_AVFX_Contact_HudFamily(bool *requested, bool *effective,
                               int *records, int *capacity)
{
    const bool on = CL_AVFX_Contact_Enabled();
    int live = 0;

    if (on) {
        live = (int)(q2px_contact_core_record_count(
                         &cc.core, Q2PX_CONTACT_RECORD_COMMITTED) +
                     q2px_contact_core_record_count(
                         &cc.core, Q2PX_CONTACT_RECORD_PROVISIONAL) +
                     q2px_contact_core_record_count(
                         &cc.core, Q2PX_CONTACT_RECORD_FADING));
    }

    if (requested)
        *requested = on;
    if (effective)
        *effective = on && live > 0;
    if (records)
        *records = live;
    if (capacity)
        *capacity = Q2PX_CONTACT_RECORD_MAX;
}

/* ------------------------------------------------------------------ */
/* Own-blood classifier bridge.                                        */
/* ------------------------------------------------------------------ */

static bool contact_own_blood(const float pos[3], void *user)
{
    (void)user;
    /* The ACCEPTED own-hit classifier, never a second heuristic.  It is asked
     * at resolution time, when the whole outer message has already supplied
     * its health and origin evidence. */
    return CL_OwnHit_IsOwnBlood(pos);
}

/* ------------------------------------------------------------------ */
/* Colour.                                                             */
/* ------------------------------------------------------------------ */

static void contact_blood_rgba(color_t *out, float alpha_scale)
{
    /* Resolved through the preset Module so the registry stays the single
     * source of truth for every value and its clamp. */
    float rr, gg, bb, aa;
    CL_AVFX_ContactPreset_BloodColor(&rr, &gg, &bb, &aa);
    out->u8[0] = (uint8_t)Q_clipf(rr * 255.0f, 0.0f, 255.0f);
    out->u8[1] = (uint8_t)Q_clipf(gg * 255.0f, 0.0f, 255.0f);
    out->u8[2] = (uint8_t)Q_clipf(bb * 255.0f, 0.0f, 255.0f);
    out->u8[3] = (uint8_t)Q_clipf(aa * alpha_scale * 255.0f, 0.0f, 255.0f);
}

/* ------------------------------------------------------------------ */
/* Pool allocation.                                                    */
/*                                                                      */
/* A stain/decal is persistent world evidence, not an interchangeable   */
/* particle.  Oldest-first made the first room disappear as soon as a   */
/* fight in the next room filled the pool, and let bullet chips evict a  */
/* rocket crater.  The shared retention policy below ranks meaning,     */
/* footprint, opacity, feed/merge history and remaining life.  Stain and */
/* decal are two Adapters at this internal seam; wounds/vapor keep their */
/* accepted transient oldest-first behaviour.                           */
/* ------------------------------------------------------------------ */

static float contact_retention_score(float footprint, float alpha,
                                     float semantic_weight,
                                     unsigned merged, int age_ms,
                                     int life_ms)
{
    float remaining = 1.0f;
    float feed = 1.0f + 0.08f * (float)min(merged, 32u);

    if (life_ms > 0)
        remaining = Q_clipf(1.0f - (float)max(0, age_ms) / (float)life_ms,
                            0.0f, 1.0f);
    /* Before the visible fade, age is only a mild tie-breaker.  Once a
     * record is near its natural end, let it yield decisively. */
    remaining = 0.25f + 0.75f * remaining;
    return max(0.01f, footprint) * max(0.01f, alpha)
         * max(0.01f, semantic_weight) * feed * remaining;
}

static int contact_stain_victim(int limit)
{
    int victim = 0;
    float victim_score = FLT_MAX;
    bool victim_fading = false;
    int now = cls.realtime;

    for (int i = 0; i < limit; i++) {
        const contact_stain_t *s = &cc.stains[i];
        float radius = 0.0f;
        float semantic = s->kind == CONTACT_STAIN_KIND_POOL ? 8.0f
                       : s->kind == CONTACT_STAIN_KIND_DRIP ? 0.35f : 1.0f;
        int age = max(0, now - s->birth_ms);
        bool fading = s->life_ms <= 0
                   || age >= (int)((float)s->life_ms * 0.72f);
        float score;

        for (int k = 0; k < R_AVFX_FAN_N; k++)
            radius = max(radius, s->rec.extents[k]);
        radius *= max(0.05f, s->scale);
        score = contact_retention_score(radius * radius, s->alpha, semantic,
                                        s->merged, age, s->life_ms);
        if (i == 0 || (fading && !victim_fading)
            || (fading == victim_fading && score < victim_score)
            || (fading == victim_fading && score == victim_score
                && s->birth_ms < cc.stains[victim].birth_ms)) {
            victim = i;
            victim_score = score;
            victim_fading = fading;
        }
    }
    return victim;
}

static int contact_decal_victim(int limit)
{
    int victim = 0;
    float victim_score = FLT_MAX;
    bool victim_fading = false;
    int now = cls.realtime;

    for (int i = 0; i < limit; i++) {
        const contact_decal_t *d = &cc.decals[i];
        float semantic = d->style >= R_AVFX_CONTACT_DECAL_BLAST_SOOT ? 8.0f
                       : d->style == R_AVFX_CONTACT_DECAL_RAIL_GROOVE ? 4.0f
                       : d->style == R_AVFX_CONTACT_DECAL_CLUSTER_HEAVY ? 2.0f
                       : d->style == R_AVFX_CONTACT_DECAL_CLUSTER ? 1.5f
                       : d->style == R_AVFX_CONTACT_DECAL_PUNCTURE ? 0.6f
                       : 1.0f;
        int age = max(0, now - d->birth_ms);
        bool fading = d->life_ms <= 0
                   || age >= (int)((float)d->life_ms * 0.80f);
        float score = contact_retention_score(d->size * d->size, d->alpha,
                                              semantic, d->merged, age,
                                              d->life_ms);

        if (i == 0 || (fading && !victim_fading)
            || (fading == victim_fading && score < victim_score)
            || (fading == victim_fading && score == victim_score
                && d->birth_ms < cc.decals[victim].birth_ms)) {
            victim = i;
            victim_score = score;
            victim_fading = fading;
        }
    }
    return victim;
}

#define CONTACT_ALLOC(pool, count, cap_expr, birth_field)                   \
    do {                                                                    \
        int cap = cap_expr;                                                 \
        int limit = min(cap, (int)(sizeof(pool) / sizeof(pool[0])));        \
        slot = NULL;                                                        \
        if (limit <= 0)                                                     \
            break;                                                          \
        for (int i = 0; i < limit; i++) {                                   \
            if (!pool[i].active) { slot = &pool[i]; break; }                \
        }                                                                   \
        if (!slot) {                                                        \
            int oldest = 0;                                                 \
            for (int i = 1; i < limit; i++)                                 \
                if (pool[i].birth_field < pool[oldest].birth_field)         \
                    oldest = i;                                             \
            slot = &pool[oldest];                                           \
            count--;                                                        \
        }                                                                   \
        count++;                                                            \
    } while (0)

static contact_stain_t *contact_stain_alloc(void)
{
    contact_stain_t *slot = NULL;
    int limit = min(cc.cfg.max_surface_blood, CONTACT_STAIN_POOL);

    if (limit <= 0)
        return NULL;
    for (int i = 0; i < limit; i++) {
        if (!cc.stains[i].active) {
            slot = &cc.stains[i];
            break;
        }
    }
    if (!slot) {
        slot = &cc.stains[contact_stain_victim(limit)];
        cc.stain_count--;
    }
    cc.stain_count++;
    memset(slot, 0, sizeof(*slot));
    return slot;
}

static contact_decal_t *contact_decal_alloc(void)
{
    contact_decal_t *slot = NULL;
    int limit = min(cc.cfg.max_decals, CONTACT_DECAL_POOL);

    if (limit <= 0)
        return NULL;
    for (int i = 0; i < limit; i++) {
        if (!cc.decals[i].active) {
            slot = &cc.decals[i];
            break;
        }
    }
    if (!slot) {
        slot = &cc.decals[contact_decal_victim(limit)];
        cc.decal_count--;
    }
    cc.decal_count++;
    memset(slot, 0, sizeof(*slot));
    return slot;
}

static contact_wound_t *contact_wound_alloc(void)
{
    contact_wound_t *slot;
    CONTACT_ALLOC(cc.wounds, cc.wound_count, cc.cfg.max_model_marks, birth_ms);
    if (slot)
        memset(slot, 0, sizeof(*slot));
    return slot;
}

static contact_vapor_t *contact_vapor_alloc(void)
{
    contact_vapor_t *slot;
    CONTACT_ALLOC(cc.vapor, cc.vapor_count, cc.cfg.max_vapor, birth_ms);
    if (slot)
        memset(slot, 0, sizeof(*slot));
    return slot;
}

static contact_debris_t *contact_debris_alloc(void)
{
    contact_debris_t *slot;
    CONTACT_ALLOC(cc.debris, cc.debris_count, cc.cfg.max_debris, birth_ms);
    if (slot)
        memset(slot, 0, sizeof(*slot));
    return slot;
}

static contact_droplet_t *contact_droplet_alloc(void)
{
    int limit = min(cc.cfg.max_droplets, CONTACT_DROPLET_POOL);
    contact_droplet_t *slot = NULL;
    int oldest = -1;

    if (limit <= 0)
        return NULL;
    for (int i = 0; i < limit; i++) {
        if (!cc.droplets[i].active) {
            slot = &cc.droplets[i];
            break;
        }
        if (oldest < 0 || cc.droplets[i].age_ms > cc.droplets[oldest].age_ms)
            oldest = i;
    }
    if (!slot) {
        slot = &cc.droplets[oldest];
        cc.droplet_count--;
    }
    cc.droplet_count++;
    memset(slot, 0, sizeof(*slot));
    return slot;
}

/* ------------------------------------------------------------------ */
/* Spawning.                                                           */
/* ------------------------------------------------------------------ */

static float contact_rand(uint32_t seed, uint32_t salt)
{
    return CL_AVFX_StainRand01(seed, salt);
}

static void contact_spawn_debris(const q2px_stain_receiver_t *rec,
                                 q2px_contact_weapon_t weapon,
                                 uint32_t seed)
{
    float coeff, size_scale;
    int count;

    if (!rec || !cc.cfg.debris || cc.cfg.max_debris <= 0)
        return;
    coeff = cc.cfg.debris_amount * cc.cfg.weapon_debris[weapon] * cc.cfg.lod;
    size_scale = cc.cfg.debris_size * cc.cfg.weapon_debris_size[weapon];
    if (coeff <= 0.001f || size_scale <= 0.001f
        || cc.cfg.debris_lifetime_ms == 0)
        return;

    /* The weapon coefficient is the power tier.  Pellet weapons resolve each
     * pellet independently, so their intentionally small per-contact number
     * still produces a full-shot shower without exploding the hard budget. */
    count = Q_clip((int)floorf(8.0f * coeff + 0.5f), 1, 32);
    for (int i = 0; i < count; i++) {
        contact_debris_t *d = contact_debris_alloc();
        float u, v, lift, tangent_speed;
        if (!d)
            break;
        u = contact_rand(seed, 0xD310u + (uint32_t)i * 3u) - 0.5f;
        v = contact_rand(seed, 0xD311u + (uint32_t)i * 3u) - 0.5f;
        lift = 65.0f + 125.0f * contact_rand(seed,
                                             0xD312u + (uint32_t)i * 3u);
        tangent_speed = 80.0f + 150.0f * min(coeff, 2.5f);
        d->active = true;
        d->birth_ms = cls.realtime;
        d->life_ms = (int)cc.cfg.debris_lifetime_ms;
        d->size = (0.75f + 1.65f * contact_rand(seed,
                                                0xD400u + (uint32_t)i))
                * size_scale;
        d->seed = seed ^ ((uint32_t)(i + 1) * 0x9E3779B9u);
        VectorMA(rec->pos, 1.0f, rec->normal, d->pos);
        VectorCopy(d->pos, d->prev_pos);
        VectorScale(rec->normal, lift, d->vel);
        VectorMA(d->vel, u * tangent_speed, rec->axis_u, d->vel);
        VectorMA(d->vel, v * tangent_speed, rec->axis_v, d->vel);
        cc.diag.debris_spawned++;
    }
}

static void contact_spawn_stain(const q2px_stain_receiver_t *rec,
                                contact_stain_kind_t kind, float alpha,
                                float scale, int life_ms, int spread_ms,
                                uint32_t seed, int actor, uint32_t generation)
{
    contact_stain_t *s;
    float radius;

    if (!cc.cfg.blood_surface || life_ms <= 0)
        return;
    if (rec->kind == Q2PX_STAIN_RECEIVER_WATER && !cc.cfg.blood_water)
        return;
    if (rec->kind == Q2PX_STAIN_RECEIVER_PUDDLE && !cc.cfg.blood_water)
        return;

    /* The receiver clipped its rays at the radius it was TRACED with, so a
     * scale above 1 would draw the sheet past the surface it was fitted to -
     * over a ledge, through a wall, off the edge of a step.  Liquid cannot do
     * that, so the sheet may only ever shrink inside its own clip. */
    scale = Q_clipf(scale, 0.05f, 1.0f);

    radius = rec->extents[0];
    for (int i = 1; i < R_AVFX_FAN_N; i++)
        radius = max(radius, rec->extents[i]);
    radius *= scale;

    /* Merge into the sheet that is already there.  Without this a chaingun
     * burst lays twenty overlapping discs a tenth of a second apart, which
     * reads as one flat carpet of uniform red, costs twenty times the
     * overdraw, and overflows the draw batch (the batch then drops whichever
     * sheets happen to sort last, so whole areas blink as the camera moves). */
    for (int i = 0; i < CONTACT_STAIN_POOL; i++) {
        contact_stain_t *o = &cc.stains[i];
        float merge_radius, o_radius = 0.0f;
        if (!o->active)
            continue;
        /* Liquid on one floor is ONE liquid: a drip or a splash landing on
         * a pool thickens the pool, a drip landing on a splash thickens the
         * splash.  Keeping the kinds apart stacked hundreds of drip sheets
         * under a corpse (PO 2026-08-28 16:37: 768/768 live sheets, 742
         * drawn per frame, 200 -> 60 fps facing the carpet).  Only a POOL
         * never merges INTO a smaller kind (it is the corpse's own record). */
        if (o->kind != (uint8_t)kind
            && !(kind == CONTACT_STAIN_KIND_DRIP
                 || (kind == CONTACT_STAIN_KIND_SPLASH
                     && o->kind == CONTACT_STAIN_KIND_POOL)))
            continue;
        if (DotProduct(o->rec.normal, rec->normal) < 0.94f)
            continue;
        for (int k = 0; k < R_AVFX_FAN_N; k++)
            o_radius = max(o_radius, o->rec.extents[k]);
        o_radius *= o->scale;
        /* Absorb only what lands INSIDE the sheet's core; a drop at the
         * fringe or beyond starts a new sheet there, so a pool SPREADS
         * across the floor instead of stopping at its first sheets (PO
         * 2026-08-28 17:22: "pools no longer large, only small patches").
         * The old net, 0.85 * (r_old + r_new), swallowed every drop within
         * nearly two radii, so once merging never stopped nothing could grow.
         * Overlap between neighbours stays under ~30 %, so the stacking that
         * filled the pool to its cap cannot return. */
        merge_radius = max(8.0f, 0.50f * o_radius);   /* 0.70 left gaps between
                                                       * neighbours (PO 18:02) */
        /* Under pool pressure, merging beats EVICTION: with the pool nearly
         * full every allocation silently deletes the oldest sheet, and the
         * player watches pools vanish long before their configured
         * lifetime (his 600 s read as "a minute or two").  Widen the merge
         * net as the pool fills so fresh spatter thickens what is already
         * there instead of costing an old pool its slot. */
        {
            int cap = max(1, cc.cfg.max_surface_blood);
            float fullness = (float)cc.stain_count / (float)cap;
            if (fullness > 0.70f)
                merge_radius *= 1.0f + 3.0f * (fullness - 0.70f) / 0.30f;
        }
        if (Distance(o->rec.pos, rec->pos) > merge_radius)
            continue;
        /* Never stop absorbing: a sheet that has taken everything it can
         * (scale 1, alpha 1) still swallows the drop for free, while the old
         * 200-merge cut-off started a NEW sheet on top of it for every drop
         * after that - the stacking that filled the pool to its cap. */
        if (o->merged < 255)
            o->merged++;
        /* The sheet grows toward its own clipped limit and never past it. */
        o->scale = min(1.0f, o->scale + (1.0f - o->scale) * 0.22f);
        o->alpha = min(1.0f, o->alpha + alpha * 0.10f);
        /* Feeding a sheet restarts neither its spread nor its lifetime: a pool
         * that keeps being fed thickens, it does not become immortal. */
        if (life_ms > o->life_ms)
            o->life_ms = life_ms;
        cc.diag.stains_merged++;
        return;
    }

    s = contact_stain_alloc();
    if (!s)
        return;
    s->active = true;
    s->rec = *rec;
    /* Bake the irregular silhouette into the fan itself, once.  Two low
     * harmonics of the fan angle, seeded, so no two sheets share an outline
     * and none of them is a disc. */
    {
        float p1 = contact_rand(seed, 0x51E1u) * 6.2831853f;
        float p2 = contact_rand(seed, 0x51E2u) * 6.2831853f;
        for (int i = 0; i < R_AVFX_FAN_N; i++) {
            float a_ = (float)i * (6.2831853f / (float)R_AVFX_FAN_N);
            float w = 0.74f + 0.26f * (0.5f * sinf(a_ * 3.0f + p1)
                                     + 0.5f * sinf(a_ * 5.0f - p2));
            s->rec.extents[i] = rec->extents[i] * w;
        }
    }
    s->birth_ms = cls.realtime;
    s->spread_ms = max(1, spread_ms);
    s->life_ms = life_ms;
    s->alpha = alpha;
    s->scale = scale;
    s->seed = seed;
    s->kind = (uint8_t)kind;
    s->actor_entity = actor;
    s->actor_generation = generation;

    /* Extra: carry the sheet over the lip.  A sheet fitted to one face stops
     * exactly at that face's edge, which is correct for the face and wrong for
     * the liquid - the PO saw sheets ending in mid-air at a ledge, reading as
     * plastic rather than blood.  At the Extra tier the run-off continues onto
     * whatever surface the accepted edge probe says it lands on.  Bounded to
     * two companions so a pool cannot cascade down a stairwell. */
    if (cc.cfg.quality >= 3 && kind != CONTACT_STAIN_KIND_DRIP) {
        static const float wrap_dirs[4][2] = {
            { 1.0f, 0.0f }, { -1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, -1.0f }
        };
        int spawned = 0;
        for (int i = 0; i < 4 && spawned < 2; i++) {
            vec3_t dir, land, land_n;
            q2px_stain_receiver_t next;
            VectorScale(rec->axis_u, wrap_dirs[i][0], dir);
            VectorMA(dir, wrap_dirs[i][1], rec->axis_v, dir);
            if (!CL_AVFX_StainEdgeWrap(rec->pos, rec->normal, dir, radius,
                                       land, land_n))
                continue;
            if (!CL_AVFX_StainReceiver_Resolve(land, land_n, radius * 0.55f,
                                               seed + 0x5EED0u + (uint32_t)i,
                                               Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                               &next))
                continue;
            contact_spawn_stain(&next, CONTACT_STAIN_KIND_DRIP, alpha * 0.75f,
                                0.8f, life_ms, spread_ms * 2,
                                seed ^ (0xA5A5u * (uint32_t)(i + 1)),
                                actor, generation);
            spawned++;
        }
    }

    if (kind != CONTACT_STAIN_KIND_POOL && rec->kind == Q2PX_STAIN_RECEIVER_SOLID
        && fabsf(rec->normal[2]) <= 0.5f) {
        /* A wall splat may run.  The path is bounded and stays on connected
         * surface topology; it stops at a real edge or a receiver change. */
        int n = CL_AVFX_StainReceiver_DripPath(rec, 64.0f * scale, seed,
                                               s->drip);
        s->drip_count = (uint8_t)n;
    }
    cc.diag.stains_spawned++;
}

/* Runs one spray request from its cursor.  Returns false when the frame's
 * probe budget or the deadline stopped it: the cursor is kept and the request
 * continues in the next frame. */
static bool contact_spray_run_(contact_spray_req_t *q, uint64_t deadline_us)
{
    const float *origin = q->origin;
    const float *dir = q->dir;
    const q2px_contact_decision_t *dec = &q->dec;
    const int count = q->count;
    const float speed = q->speed, mass = q->mass;
    const bool vapor = q->vapor;
    float velocity_scale, spread_scale, size_scale;
    float gravity_scale, drag_scale, g;
    vec3_t up, right;

    CL_AVFX_ContactPreset_SprayScales(&velocity_scale, &spread_scale,
                                      &size_scale);
    CL_AVFX_StainTangentBasis(dir, right, up);
    CL_AVFX_ContactPreset_PhysicsScales(&gravity_scale, &drag_scale);
    (void)drag_scale;
    g = 800.0f * max(0.05f, gravity_scale);

    for (int i = q->next; i < count; i++) {
        contact_droplet_t *d;
        float a, b, c, s, flight;
        vec3_t v0, endpoint, hit_dir;
        q2px_stain_receiver_t rec;
        bool landed = false;

        /* Every drop costs one landing probe.  When the frame's probe budget
         * or its time budget is spent the spray pauses and resumes next
         * frame: the same drops, spread over frames, never a stalled frame. */
        if (!vapor && (cc.probes_used >= cc.cfg.max_collision_probes
                       || ((i & 7) == 7 && Sys_Microseconds() >= deadline_us))) {
            q->next = i;
            return false;
        }

        d = contact_droplet_alloc();
        if (!d)
            return true;        /* pool full: the rest of this spray is lost */
        a = contact_rand(dec->seed, 0x100u + (uint32_t)i * 3u) - 0.5f;
        b = contact_rand(dec->seed, 0x101u + (uint32_t)i * 3u) - 0.5f;
        c = contact_rand(dec->seed, 0x102u + (uint32_t)i * 3u);

        /* Impact direction + surface rejection + weapon impulse + a seeded
         * angular spread; never a uniform cone. */
        VectorScale(dir, speed * (0.55f + 0.45f * c) * velocity_scale, v0);
        VectorMA(v0, a * speed * 0.85f * spread_scale, right, v0);
        VectorMA(v0, b * speed * 0.85f * spread_scale, up, v0);

        s = 0.5f + 1.5f * contact_rand(dec->seed, 0x200u + (uint32_t)i);
        flight = 0.22f + 0.45f * contact_rand(dec->seed,
                                              0x300u + (uint32_t)i);

        d->active = true;
        d->gravity = g;
        d->size = s * size_scale;
        d->mass = mass * (0.4f + 0.9f * s);
        d->seed = dec->seed ^ (uint32_t)(i * 0x9E3779B9u);
        d->vapor = vapor;
        d->satellites = (uint8_t)((i % 3) == 0 ? 2 : 0);
        VectorCopy(origin, d->origin0);
        VectorCopy(origin, d->pos);
        VectorCopy(origin, d->prev_pos);

        if (vapor) {
            /* Residue motes rise and dissipate; they have nothing to land on
             * and never leave a mark. */
            VectorCopy(v0, d->vel);
            d->gravity = -0.15f * g;
            d->flight_ms = (int)(flight * 1000.0f);
            d->life_ms = d->flight_ms;
            cc.diag.droplets_spawned++;
            continue;
        }

        /* Where this arc would end if nothing were in the way. */
        VectorMA(origin, flight, v0, endpoint);
        endpoint[2] -= 0.5f * g * flight * flight;
        VectorSubtract(endpoint, origin, hit_dir);

        cc.probes_used++;
        cc.diag.probes++;
        if (VectorLength(hit_dir) > 1.0f
            && CL_AVFX_StainReceiver_Trace(origin, hit_dir,
                                           VectorLength(hit_dir),
                                           3.0f + 9.0f * d->mass, d->seed,
                                           Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                           &rec)) {
            landed = true;
        } else {
            /* Nothing along the arc: let it fall the rest of the way and land
             * on whatever is below, so a drop thrown into open space still
             * ends on the floor instead of evaporating in mid-air. */
            cc.probes_used++;
            cc.diag.probes++;
            if (CL_AVFX_StainReceiver_Trace(endpoint,
                                            (const float[3]){ 0, 0, -1 },
                                            600.0f, 3.0f + 9.0f * d->mass,
                                            d->seed,
                                            Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                            &rec)) {
                landed = true;
                flight += sqrtf(max(0.0f, 2.0f * Distance(endpoint, rec.pos)
                                          / max(1.0f, g)));
            }
        }

        if (landed) {
            cc.diag.droplets_landed++;
            /* Refit the arc so it passes EXACTLY through the landing point:
             * v = (p1 - p0 - 0.5*g*t^2) / t.  The drop then flies a real
             * ballistic curve and arrives where the world actually is. */
            vec3_t delta;
            float t = max(0.05f, flight);
            VectorSubtract(rec.pos, origin, delta);
            delta[2] += 0.5f * g * t * t;
            VectorScale(delta, 1.0f / t, d->vel);
            d->flight_ms = (int)(t * 1000.0f);
            d->has_land = true;
            d->land = rec;
        } else {
            cc.diag.droplets_lost++;
            VectorCopy(v0, d->vel);
            d->flight_ms = (int)(flight * 1000.0f);
        }
        d->life_ms = d->flight_ms;
        cc.diag.droplets_spawned++;
    }
    return true;
}

/* Drains the spray queue in order under this frame's probe budget and
 * CONTACT_SPRAY_BUDGET_US of spray time; what remains carries over. */
static void contact_spray_drain_(void)
{
    const uint64_t t0 = Sys_Microseconds();
    const unsigned spent = cc.diag.spray_us_frame;
    const uint64_t deadline = spent >= CONTACT_SPRAY_BUDGET_US
                            ? t0 : t0 + (CONTACT_SPRAY_BUDGET_US - spent);

    while (cc.spray_count > 0) {
        contact_spray_req_t *q = &cc.spray[0];
        if (!q->vapor && Sys_Microseconds() >= deadline)
            break;
        if (!contact_spray_run_(q, deadline))
            break;
        cc.spray_count--;
        if (cc.spray_count > 0)
            memmove(&cc.spray[0], &cc.spray[1],
                    (size_t)cc.spray_count * sizeof(cc.spray[0]));
    }
    cc.diag.spray_us_frame += (unsigned)(Sys_Microseconds() - t0);
}

static void contact_spawn_droplets(const vec3_t origin, const vec3_t dir,
                                   const q2px_contact_decision_t *dec,
                                   int count, float speed, float mass,
                                   bool vapor)
{
    contact_spray_req_t *q;

    if (!cc.cfg.blood_spray && !vapor)
        return;
    if (count <= 0)
        return;
    if (cc.spray_count >= CONTACT_SPRAY_QUEUE) {
        /* Overflow: the oldest request yields, counted. */
        cc.diag.spray_dropped++;
        cc.spray_count--;
        memmove(&cc.spray[0], &cc.spray[1],
                (size_t)cc.spray_count * sizeof(cc.spray[0]));
    }
    q = &cc.spray[cc.spray_count++];
    VectorCopy(origin, q->origin);
    VectorCopy(dir, q->dir);
    q->dec = *dec;
    q->count = count;
    q->next = 0;
    q->speed = speed;
    q->mass = mass;
    q->vapor = vapor;
    contact_spray_drain_();
}

static void contact_spawn_wound(const q2px_contact_decision_t *dec)
{
    const centity_t *cent;
    contact_wound_t *w;
    vec3_t local;

    if (!cc.cfg.blood_model || !dec->have_actor)
        return;
    if (dec->actor_entity <= 0 || dec->actor_entity >= MAX_EDICTS)
        return;
    if (cc.cfg.model_lifetime_ms == 0)
        return;

    cent = &cl_entities[dec->actor_entity];
    if (!cent->current.modelindex)
        return;
    /* The ONE host contract (avfx_contact_eligibility.h): never a pickup,
     * never a mechanical body.  Shared with collection and expiration. */
    if (!q2px_contact_wound_host_eligible(true, cent->current.effects,
                                          cent->current.renderfx,
                                          (int)dec->material.cls)) {
        cc.diag.wound_refused++;
        return;
    }

    w = contact_wound_alloc();
    if (!w)
        return;
    w->active = true;
    w->entity = dec->actor_entity;
    w->generation = dec->actor_generation;
    w->model_id = (uint32_t)cent->current.modelindex;
    w->birth_ms = cls.realtime;
    w->life_ms = (int)cc.cfg.model_lifetime_ms;
    w->seed = dec->seed;
    w->alpha = 1.0f;
    w->size = 1.0f;

    /* The anchor is resolved ONCE, on the client, against the registered model
     * cache — stable data between R_BeginRegistration/EndRegistration, and no
     * per-frame refresh state (Hard Rule #31). */
    VectorSubtract(dec->pos, cent->current.origin, local);
    {
        const uint64_t t0 = Sys_Microseconds();
        w->anchored = R_AvfxContact_ResolveMeshAnchor(
            cl.model_draw[cent->current.modelindex], cent->current.frame,
            local, R_AVFX_CONTACT_WOUND_FRAGMENTS, &w->anchor);
        cc.diag.anchor_us_frame += (unsigned)(Sys_Microseconds() - t0);
        cc.diag.anchors_frame++;
    }
    if (!w->anchored) {
        /* A failed resolver produces NO model wound.  The old "attached wet
         * splat card" was never implemented: the renderer drew model
         * triangle 0 of the zero-initialised anchor - the PO's exact sharp
         * triangle (Codex 2026-08-29 1.3).  The spray / surface response of
         * the same decision stands on its own. */
        w->active = false;
        cc.wound_count--;
        cc.diag.wound_refused++;
        return;
    }
    cc.diag.wounds_spawned++;
}

static void contact_spawn_vapor(const vec3_t origin, const q2px_contact_decision_t *dec,
                                bool body_release)
{
    float residue, smoke, height;
    int lobes;

    if (!cc.cfg.vaporize)
        return;
    CL_AVFX_ContactPreset_VaporScales(&residue, &smoke, &height);

    /* Scorched residue on the target and the nearest valid receiver. */
    if (residue > 0.0f && cc.cfg.vapor_residue_lifetime_ms > 0) {
        contact_vapor_t *v = contact_vapor_alloc();
        if (v) {
            v->active = true;
            VectorCopy(origin, v->pos);
            v->birth_ms = cls.realtime;
            v->life_ms = (int)cc.cfg.vapor_residue_lifetime_ms;
            v->size = (body_release ? 26.0f : 9.0f) * residue;
            v->alpha = 0.55f;
            v->seed = dec->seed ^ 0x5EEDu;
            v->kind = R_AVFX_CONTACT_VAPOR_RESIDUE;
            cc.diag.vapor_spawned++;
        }
    }

    /* Layered smoke above and around the body volume. */
    lobes = body_release ? (int)(6.0f * smoke) : (int)(2.0f * smoke);
    for (int i = 0; i < lobes; i++) {
        contact_vapor_t *v = contact_vapor_alloc();
        float a, b;
        if (!v)
            break;
        a = contact_rand(dec->seed, 0x400u + (uint32_t)i) - 0.5f;
        b = contact_rand(dec->seed, 0x401u + (uint32_t)i) - 0.5f;
        v->active = true;
        VectorCopy(origin, v->pos);
        v->pos[0] += a * 22.0f;
        v->pos[1] += b * 22.0f;
        v->pos[2] += (float)i * 6.0f * height;
        VectorSet(v->vel, a * 3.0f, b * 3.0f, 12.0f * height);
        v->birth_ms = cls.realtime;
        /* Staggered: lobes that all expire together make the cloud change
         * shape in one jump, which reads as a convulsion rather than as gas
         * thinning out. */
        v->life_ms = (int)((float)cc.cfg.vapor_smoke_lifetime_ms
                           * (0.55f + 0.75f * contact_rand(dec->seed,
                                                           0x480u + (uint32_t)i)));
        v->size = (10.0f + 5.0f * (float)i) * smoke;
        v->alpha = 0.55f;
        v->seed = dec->seed ^ (0x600u + (uint32_t)i);
        v->kind = R_AVFX_CONTACT_VAPOR_SMOKE;
        cc.diag.vapor_spawned++;
    }

    /* Heat shimmer is capability-gated; its disabled behaviour is a clean
     * no-op, never a fallback that changes the rest of the effect. */
    if (body_release && CL_AVFX_ContactPreset_HeatHazeWanted()
        && R_AvfxContact_HeatHazeSupported()) {
        contact_vapor_t *v = contact_vapor_alloc();
        if (v) {
            v->active = true;
            VectorCopy(origin, v->pos);
            v->pos[2] += 12.0f;
            v->birth_ms = cls.realtime;
            v->life_ms = min(2500, (int)cc.cfg.vapor_smoke_lifetime_ms);
            v->size = 30.0f;
            v->alpha = 0.35f;
            v->seed = dec->seed ^ 0x7A2Eu;
            v->kind = R_AVFX_CONTACT_VAPOR_HAZE;
            cc.diag.vapor_spawned++;
        }
    }
}

/* Weapon- and material-specific surface decal. */
static void contact_spawn_decal(const q2px_stain_receiver_t *rec,
                                q2px_contact_weapon_t weapon, uint32_t seed,
                                float coefficient, float obliqueness)
{
    contact_decal_t *d;
    float size_scale, alpha, roughness;
    int life_ms;
    uint8_t style = R_AvfxContact_DecalStyleForWeapon((int)weapon);

    if (!cc.cfg.decals || coefficient <= 0.0f)
        return;
    CL_AVFX_ContactPreset_DecalScales(&size_scale, &alpha, &roughness);
    life_ms = (int)cc.cfg.decal_lifetime_ms;
    if (life_ms <= 0)
        return;

    /* Merge only a mark that lands essentially ON another one - the same shot
     * arriving twice (a predicted mark and its own server confirmation), or a
     * burst putting two rounds through one hole.
     *
     * The radius used to be 2.5x the mark's own size, which for a rocket
     * scorch is a hundred and ten world units: every later shot anywhere near
     * an earlier one was swallowed, so the wall simply stopped taking damage.
     * A shot next to a crater must leave its own crater. */
    for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
        contact_decal_t *o = &cc.decals[i];
        float merge_radius;
        if (!o->active || o->style != style)
            continue;
        /* Blast craters are landmarks: two rockets a few units apart are
         * two craters, so they merge only at near-exact overlap.  Bullet
         * chips keep the wider radius. */
        bool blast = style >= R_AVFX_CONTACT_DECAL_BLAST_SOOT;
        merge_radius = max(2.0f, (blast ? 0.08f : 0.22f) * o->size);
        if (Distance(o->rec.pos, rec->pos) > merge_radius)
            continue;
        if (DotProduct(o->rec.normal, rec->normal) < 0.9f)
            continue;
        if (o->merged >= 255)
            break;
        o->merged++;
        /* Growth may saturate; it must never SHRINK the mark - the old
         * min(size*1.06, 48) collapsed an 86-unit rocket crater to 48 the
         * moment a second rocket landed beside it (the PO's "every later
         * shot leaves nothing"). */
        o->size = min(o->size * 1.06f, max(48.0f, o->size));
        o->birth_ms = cls.realtime;
        /* A predicted mark can be born before Surface Materials topology is
         * resolvable, while its server-confirmed twin arrives with a valid
         * attachment.  Refresh the generation-checked tuple as one unit so a
         * merge never freezes the crater on the flat fallback. */
        if (rec->solid_face >= 0 && rec->solid_gen != 0) {
            o->rec.solid_face = rec->solid_face;
            o->rec.solid_group = rec->solid_group;
            o->rec.solid_gen = rec->solid_gen;
        }
        cc.diag.decals_merged++;
        return;
    }

    d = contact_decal_alloc();
    if (!d)
        return;
    d->active = true;
    d->rec = *rec;
    d->birth_ms = cls.realtime;
    d->life_ms = life_ms;
    d->size = R_AvfxContact_DecalBaseSize(style) * size_scale * coefficient;
    d->alpha = alpha;
    d->roughness = roughness;
    d->obliqueness = Q_clipf(obliqueness, 0.0f, 1.0f);
    d->seed = seed;
    d->style = style;
    d->wet = (rec->kind == Q2PX_STAIN_RECEIVER_WATER
              || rec->kind == Q2PX_STAIN_RECEIVER_PUDDLE);
    /* Cache at birth, not per vertex/frame. The rigid receiver's lifted point
     * is on the liquid side of the bed. Organic water films keep their late
     * pass; only actual submerged solid damage belongs behind the water. */
    d->underwater = rec->kind == Q2PX_STAIN_RECEIVER_SOLID && cl.bsp &&
        (CM_PointContents(rec->pos, cl.bsp->nodes, cl.csr.extended) & MASK_WATER);

    cc.diag.decals_spawned++;

    /* Rigid BSP/material impacts fragment through the dedicated debris pool.
     * Actor vaporization keeps the vapor family; a crater never emits large
     * camera-facing smoke cards, which read as a vertical fog wall and reveal
     * themselves after the flash like a fade-in. */
}

/* ------------------------------------------------------------------ */
/* Decision presentation.                                              */
/* ------------------------------------------------------------------ */

static void contact_present_decision(const q2px_contact_decision_t *dec)
{
    const q2px_contact_weapon_profile_t *prof =
        q2px_contact_weapon_profile(dec->weapon);
    float amount, live_coeff, mass;
    q2px_stain_receiver_t rec;
    vec3_t back;
    int droplets;

    live_coeff = cc.cfg.weapon_live_blood[dec->weapon];
    amount = cc.cfg.blood_amount * cc.cfg.lod;

    if (dec->vaporize) {
        /* Vaporization is an additional visual family.  A surviving target
         * gets a brief cauterized residue; independently configured blood is
         * still emitted below.  The larger body-shaped vapor release needs
         * proven death and arrives through the corpse path. */
        contact_spawn_vapor(dec->pos, dec, false);
    }

    /* Zero is the per-weapon opt-out.  This keeps Factory BFG bloodless while
     * allowing weapons such as the Blaster to emit blood and vapor together. */
    if (!cc.cfg.blood || live_coeff <= 0.0f)
        return;

    /* Airborne spray.  Sustained fire raises the emission FREQUENCY and
     * coherence, not merely the sprite size (TZ 6.2). */
    mass = live_coeff * amount * (0.5f + 0.5f * dec->damage_proxy / 100.0f);
    droplets = (int)(6.0f + 26.0f * mass
                     * (1.0f + dec->sustained * cc.cfg.blood_sustained));
    /* Material policy (one authority, src/client/avfx_contact_material.c):
     * a MIXED body bleeds by its coefficient, and only a body whose policy
     * allows wounds/stains gets them.  MECHANICAL never reaches this
     * presenter (the core vetoes it before a decision exists). */
    droplets = (int)((float)droplets * Q_clipf(dec->material.blood, 0.0f, 1.0f));
    droplets = Q_clip(droplets, 0, 96);

    VectorNegate(dec->dir, back);
    if (droplets > 0)
        contact_spawn_droplets(dec->pos, back, dec, droplets,
                               90.0f + 130.0f * mass, mass, false);

    /* The animated model wound. */
    if (dec->material.wounds)
        contact_spawn_wound(dec);

    /* A SMALL immediate stain under the contact so a hit reads on the world
     * before the first drop lands.  It is deliberately faint and slow: the
     * visible spatter is what the drops actually carry there, and a full
     * strength disc per accepted hit is what turned sustained fire into one
     * flat carpet of red. */
    if (!dec->material.stains || droplets <= 0) {
        /* policy: no persistent surface stain for this body */
    } else if (CL_AVFX_StainReceiver_Trace(dec->pos, (const float[3]){ 0, 0, -1 },
                                    192.0f, 8.0f + 14.0f * mass, dec->seed,
                                    Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                    &rec)) {
        contact_spawn_stain(&rec, CONTACT_STAIN_KIND_SPLASH,
                            0.45f, min(1.0f, 0.45f + 0.4f * mass),
                            (int)cc.cfg.surface_lifetime_ms, 2200, dec->seed,
                            dec->have_actor ? dec->actor_entity : -1,
                            dec->actor_generation);
    } else {
        cc.diag.receiver_rejects[rec.reject]++;
    }

    (void)prof;
}

/* ------------------------------------------------------------------ */
/* Transaction.                                                        */
/* ------------------------------------------------------------------ */

static void contact_publish_config(void)
{
    CL_AVFX_ContactPreset_Config(&cc.cfg);
    cc.cfg.mode = Q2PROX_DemoVisualActive() ? Q2PX_CONTACT_DEMO
                : cl.maxclients == 1 ? Q2PX_CONTACT_LIVE_SP
                                    : Q2PX_CONTACT_LIVE_MP;
    /* The AVFX global disable is part of the effective master. */
    if (!CL_AVFX_MasterEnabled())
        cc.cfg.master_avfx = false;
    cc.cfg.connection_generation = CL_AVFX_Contact_ConnectionGeneration();
    cc.cfg.prediction_gate_open = Ghost_WeaponPredictGateOpen();
    CL_AVFX_Contact_ReadNetworkTiming(&cc.cfg.effective_rtt_ms,
                                      &cc.cfg.jitter_presentation_ms);
    /* cl_own_blood is the local player's DISPLAY choice for their own hits;
     * the same predicate the accepted own-hit filter uses (main.c hide_own).
     * The core turns it into suppress-all / one-bounded-replay decisions. */
    cc.cfg.own_blood_allowed = !cl_own_blood || cl_own_blood->integer != 0;
    q2px_contact_core_configure(&cc.core, &cc.cfg);
}

void CL_AVFX_Contact_BeginServerMessage(void)
{
    if (!cc.initialized)
        return;
    contact_publish_config();
    if (!CL_AVFX_Contact_Enabled()) {
        cc.message_open = false;
        return;
    }
    q2px_contact_core_begin_message(&cc.core, cls.realtime);
    cc.pending_mark_count = 0;
    cc.message_open = true;
}

void CL_AVFX_Contact_QueueTempEntity(const q2px_contact_te_t *te)
{
    if (!cc.message_open || !te)
        return;
    q2px_contact_core_queue_te(&cc.core, te);
}

bool CL_AVFX_Contact_QueueFleshTE(q2px_contact_te_kind_t kind,
                                  const vec3_t pos, const vec3_t dir)
{
    q2px_contact_te_t te;
    local_contact_source_t src;

    if (!cc.message_open)
        return false;

    memset(&te, 0, sizeof(te));
    te.kind = kind;
    te.server_confirmed = true;
    VectorCopy(pos, te.pos);
    VectorCopy(dir, te.dir);

    /* The accepted local fire-context resolver, sampled at queue time — the
     * same instant the stock code would have resolved it. */
    if (!Q2PROX_DemoVisualActive()
        && CL_ResolveLocalContactSource(pos, &src) && src.found) {
        te.local.resolver_match = true;
        te.local.weapon = contact_weapon_from_wsg(src.weapon);
        te.local.have_start = src.have_start;
        VectorCopy(src.start, te.local.start);
        VectorCopy(src.forward, te.local.forward);
        te.local.age_ms = src.age_ms;
        te.local.path_distance = src.path_distance;
    }

    /* One typed verdict from the single Ghost reconciliation Interface. */
    {
        q2px_predicted_contact_key_t key;
        q2px_prediction_resolution_t res =
            Ghost_ReconcileContact(pos, dir, &key);
        if (res != Q2PX_PREDICTION_UNMATCHED) {
            te.have_prediction = true;
            te.prediction_key = key;
            te.prediction_resolution = res;
        }
    }

    return q2px_contact_core_queue_te(&cc.core, &te);
}

/* Queue one impact for end-of-message attribution.  Returns false when the
 * layer is off or the queue is full, in which case nothing was recorded. */
static bool contact_queue_mark(int wsg, const vec3_t pos, const vec3_t dir,
                               bool owned)
{
    if (!cc.message_open || cc.pending_mark_count >= CONTACT_PENDING_MARK_MAX)
        return false;
    {
        int i = cc.pending_mark_count++;
        VectorCopy(pos, cc.pending_mark[i].pos);
        if (dir)
            VectorCopy(dir, cc.pending_mark[i].dir);
        else
            VectorClear(cc.pending_mark[i].dir);
        cc.pending_mark[i].wsg = wsg;
        cc.pending_mark[i].owned = owned;
    }
    return true;
}

void CL_AVFX_Contact_NoteUnresolvedImpact(const vec3_t pos, const vec3_t dir)
{
    if (cc.initialized)
        cc.diag.mark_seen++;
    if (!CL_AVFX_Contact_Enabled() || !pos) {
        if (cc.initialized)
            cc.diag.mark_off++;
        return;
    }
    if (!contact_queue_mark(0, pos, dir, false)) {
        /* Outside a server message (a predicted or fixture-driven impact):
         * resolve right here, where the ring is already whatever it is. */
        contact_resolve_mark(0, pos, dir, false, false);
    }
}

void CL_AVFX_Contact_NoteWorldImpact(int wsg, const vec3_t pos,
                                     const vec3_t dir)
{
    if (cc.initialized)
        cc.diag.mark_seen++;
    if (!CL_AVFX_Contact_Enabled() || !pos) {
        if (cc.initialized)
            cc.diag.mark_off++;
        return;
    }
    if (!contact_queue_mark(wsg, pos, dir, true))
        contact_resolve_mark(wsg, pos, dir, true, false);
}

void CL_AVFX_Contact_NoteServerWorldImpact(int wsg, const vec3_t pos,
                                          const vec3_t dir)
{
    if (!CL_AVFX_Contact_Enabled() || !pos)
        return;
    cc.diag.mark_seen++;
    /* Unlike NoteWorldImpact, the decoded family does NOT assert ownership. */
    if (!contact_queue_mark(wsg, pos, dir, false))
        contact_resolve_mark(wsg, pos, dir, false, false);
}

/* A rigid impact is oriented by the actual local shot path, not by a random
 * billboard rotation.  The projected ray becomes +axis_u, so a grazing hit
 * stretches its pit and fracture field along the physically correct trace.
 *
 * Re-probing in this new basis is mandatory.  Reusing extents measured in the
 * old basis (or neighbour-smoothing them like a water ring) can place a fan
 * vertex over a ledge even when every original BSP probe was safe. */
static float contact_orient_decal_receiver(
    q2px_stain_receiver_t *rec, const vec3_t impact_pos,
    const vec3_t source_start, const vec3_t source_forward,
    bool have_start, float radius)
{
    vec3_t path, tangent, surface_pos;
    float along_normal, obliqueness = 0.0f;

    if (!rec || rec->kind != Q2PX_STAIN_RECEIVER_SOLID)
        return 0.0f;

    if (have_start) {
        VectorSubtract(impact_pos, source_start, path);
        if (VectorNormalize(path) < 0.01f)
            have_start = false;
    }
    if (!have_start) {
        VectorCopy(source_forward, path);
        if (VectorNormalize(path) < 0.01f)
            VectorClear(path);
    }

    along_normal = DotProduct(path, rec->normal);
    if (VectorLength(path) > 0.5f) {
        obliqueness = Q_clipf(1.0f - fabsf(along_normal), 0.0f, 1.0f);
        VectorMA(path, -along_normal, rec->normal, tangent);
        if (VectorNormalize(tangent) >= 0.05f) {
            VectorCopy(tangent, rec->axis_u);
            CrossProduct(rec->normal, rec->axis_u, rec->axis_v);
            VectorNormalize(rec->axis_v);
        }
    }

    /* Solid receivers are lifted 1.35 units for z-fighting.  Edge traces must
     * start on the actual face, while the rendered anchor remains lifted. */
    VectorMA(rec->pos, -1.35f, rec->normal, surface_pos);
    CL_AVFX_StainSolidFanExtentsExact(surface_pos, rec->normal, rec->axis_u,
                                      rec->axis_v, radius, rec->extents);
    return obliqueness;
}

static void contact_resolve_mark(int wsg, const vec3_t pos, const vec3_t dir,
                                 bool owned, bool terminal_claim)
{
    q2px_contact_weapon_t weapon;
    q2px_stain_receiver_t rec;
    local_contact_source_t src;
    uint32_t seed;
    float mark_radius;
    bool have_src;
    bool found = false;
    bool want_decal, want_debris;

    memset(&src, 0, sizeof(src));
    have_src = !Q2PROX_DemoVisualActive() && (!owned && wsg != WSG_NONE
                    ? CL_ResolveLocalContactSourceForWeapon(pos,
                        (weapon_sound_group_t)wsg, terminal_claim, &src)
                    : terminal_claim && !owned
                    ? CL_ClaimLocalContactMarkSource(pos, &src)
                    : CL_ResolveLocalContactSource(pos, &src))
            && src.found;
    const bool local_source = owned || have_src;
    if (!q2px_contact_source_allowed(&cc.cfg, local_source))
        return;
    if (!have_src && !owned && wsg != WSG_NONE)
        have_src = CL_ResolveServerContactSource(pos,
                     (weapon_sound_group_t)wsg, &src) && src.found;
    if (have_src && !owned)
        wsg = (int)src.weapon;
    if (!owned) {
        /* Attribution happens HERE, after the whole message was parsed, so a
         * muzzle flash that the server wrote after its own temp entities has
         * already reached the ring. */
        if (!have_src && wsg == WSG_NONE) {
            cc.diag.mark_unowned++;
            return;
        }
    }
    /* A terminal BFG temp entity is a one-shot ownership event even when the
     * player currently disabled both presentation families. */
    if (!cc.cfg.decals && !cc.cfg.debris) {
        cc.diag.mark_off++;
        return;
    }
    cc.diag.mark_attempts++;

    weapon = contact_weapon_from_wsg((weapon_sound_group_t)wsg);
    want_decal = cc.cfg.decals && cc.cfg.weapon_decal[weapon] > 0.0f;
    want_debris = cc.cfg.debris && cc.cfg.weapon_debris[weapon] > 0.0f;
    if (!want_decal && !want_debris) {
        cc.diag.mark_zero_coeff++;
        return;
    }

    /* The seed comes from the QUANTIZED impact point and the weapon, never
     * from the clock: the provisional mark the predictor may already have left
     * for this very shot must derive the same style and orientation, so the
     * confirmation merges into it instead of landing beside it as a second,
     * differently-rotated mark. */
    seed = (uint32_t)weapon * 2654435761u;
    for (int i = 0; i < 3; i++) {
        int q = (int)floorf(pos[i] * 0.5f);
        seed = (seed ^ (uint32_t)q) * 16777619u;
    }

    /* The radius the mark will be DRAWN at, so the receiver clips its fan to
     * the real thing.  Fitting a 48-unit rocket crater to a 12-unit probe is
     * why every explosion used to leave a bullet-sized dot. */
    {
        float size_scale, alpha, roughness;
        CL_AVFX_ContactPreset_DecalScales(&size_scale, &alpha, &roughness);
        (void)alpha;
        (void)roughness;
        mark_radius = want_decal
            ? R_AvfxContact_DecalBaseSize(
                  R_AvfxContact_DecalStyleForWeapon((int)weapon))
                * size_scale * cc.cfg.weapon_decal[weapon]
            : 0.0f;
        if (want_debris)
            mark_radius = max(mark_radius,
                12.0f * cc.cfg.debris_size * cc.cfg.weapon_debris_size[weapon]);
        mark_radius = Q_clipf(mark_radius, 3.0f, 256.0f);
    }

    /* An explosion detonates in the AIR next to what it damaged, and its temp
     * entity carries no usable direction, so asking the receiver to resolve
     * "along dir" finds nothing and the biggest weapons in the game left no
     * mark at all.  Try the supplied direction first, then search outward for
     * the nearest real surface. */
    if (dir && (fabsf(dir[0]) + fabsf(dir[1]) + fabsf(dir[2])) > 0.01f
        && CL_AVFX_StainReceiver_Resolve(pos, dir, mark_radius, seed,
                                         CONTACT_RIGID_RECEIVER_FLAGS, &rec)) {
        found = true;
    } else {
        static const vec3_t probes[6] = {
            {  0.0f,  0.0f, -1.0f }, {  0.0f,  0.0f,  1.0f },
            {  1.0f,  0.0f,  0.0f }, { -1.0f,  0.0f,  0.0f },
            {  0.0f,  1.0f,  0.0f }, {  0.0f, -1.0f,  0.0f },
        };
        float best = 1.0e30f;
        for (int i = 0; i < 6; i++) {
            q2px_stain_receiver_t r;
            vec3_t probe_start;
            float d;

            /* Explosion TEs commonly put `pos` exactly on the BSP plane.
             * Tracing FROM that plane can be reported as startsolid (or miss
             * the face altogether, depending on which side was quantised).
             * Back up four units on the air side of each candidate ray, then
             * cross the original point.  The correct probe now has a real
             * air->solid intersection; wrong-side probes remain rejectable. */
            VectorMA(pos, -4.0f, probes[i], probe_start);
            if (!CL_AVFX_StainReceiver_Trace(probe_start, probes[i],
                                             mark_radius + 4.0f,
                                             mark_radius, seed,
                                             CONTACT_RIGID_RECEIVER_FLAGS, &r))
                continue;
            d = Distance(pos, r.pos);
            if (d >= best)
                continue;
            best = d;
            rec = r;
            found = true;
        }
    }

    if (found) {
        float obliqueness = 0.0f;
        if (have_src && (int)src.weapon == wsg) {
            obliqueness = contact_orient_decal_receiver(
                &rec, pos, src.start, src.forward, src.have_start, mark_radius);
        } else if (rec.kind == Q2PX_STAIN_RECEIVER_SOLID) {
            /* No trustworthy damage ray: retain the canonical basis but still
             * replace the liquid-smoothed boundary with exact BSP extents. */
            vec3_t no_path = { 0.0f, 0.0f, 0.0f };
            obliqueness = contact_orient_decal_receiver(
                &rec, pos, no_path, no_path, false, mark_radius);
        }
        if (want_decal)
            contact_spawn_decal(&rec, weapon, seed,
                                cc.cfg.weapon_decal[weapon], obliqueness);
        if (want_debris)
            contact_spawn_debris(&rec, weapon, seed);
        cc.diag.world_impacts++;
    } else {
        cc.diag.mark_no_surface++;
    }
}

void CL_AVFX_Contact_NoteUnownedImpact(void)
{
    if (cc.initialized)
        cc.diag.mark_unowned++;
}

void CL_AVFX_Contact_NoteDamageDealt(int amount)
{
    if (!cc.message_open)
        return;
    q2px_contact_core_note_damage_dealt(&cc.core, amount);
}

/* Snapshot the visible actor candidates from the RECEIVED frame.  Never a PVS
 * search, never a walk over all edicts (TZ 5.2.4, 11.1). */
static void contact_collect_actors(void)
{
    static q2px_contact_actor_t actors[Q2PX_CONTACT_ACTOR_MAX];
    uint32_t n = 0;

    if (!cl.frame.valid)
        return;
    for (int i = 0; i < cl.frame.numEntities && n < Q2PX_CONTACT_ACTOR_MAX; i++) {
        int parse_idx = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        const centity_state_t *st = &cl.entityStates[parse_idx];
        int entnum = st->number;
        const centity_t *cent;
        q2px_contact_actor_t *a;
        vec3_t origin;

        if (entnum <= 0 || entnum >= MAX_EDICTS)
            continue;
        if (!st->modelindex)
            continue;
        /* R47 (PO video 23:02, the "stuck triangle" on a medkit): a rotating
         * pickup is never a body.  EF_ROTATE is the protocol fact the game
         * sets on every item it places or drops (g_items.c); bullets pass
         * through items; an item is not in the material registry, so it fell
         * into the UNKNOWN class - wounds allowed - and a pellet meant for
         * the monster behind it anchored a wound fragment to the medkit mesh.
         * Not an actor at all: attribution goes to the body.
         * R51 (PO video 00:29, the triangle came back): Q2 health packs do
         * NOT rotate, so EF_ROTATE alone missed the medkit; RF_GLOW is what
         * SpawnItem gives EVERY pickup (g_items.c: ent->s.renderfx =
         * RF_GLOW) and no monster, player or corpse ever carries it. */
        if (!q2px_contact_actor_eligible(true, st->effects, st->renderfx))
            continue;

        cent = &cl_entities[entnum];
        a = &actors[n];
        memset(a, 0, sizeof(*a));
        a->entity_number = entnum;
        a->generation = cc.entity_generation[entnum];
        a->is_local_player = (entnum == cl.frame.clientNum + 1);
        a->alive = true;
        a->frame = st->frame;
        a->model_id = (uint32_t)st->modelindex;
        a->base_player_model = (entnum >= 1 && entnum <= cl.maxclients);
        a->death_frame_first = 0;
        a->death_frame_last = 0;
        a->have_death_frames = R_AvfxContact_MonsterDeathFrames(
            cl.configstrings[cl.csr.models + st->modelindex],
            &a->death_frame_first, &a->death_frame_last);

        /* The ONE material / biology policy of this actor, from the exact
         * configstring model path (players through the player identity path),
         * cached by model identity + entity generation + world epoch.  The
         * death-frame table above is animation evidence only and is never
         * read as proof of tissue (PO dispatch 2026-08-28 E). */
        q2px_contact_material_classify(
            entnum, (uint32_t)st->modelindex, a->generation,
            (uint32_t)cl.servercount,
            cl.configstrings[cl.csr.models + st->modelindex],
            a->base_player_model, &a->material);
        cc.entity_material_cls[entnum] = (uint8_t)a->material.cls;

        /* Jitter Shield owns the DISPLAYED remote transform.  A contact must
         * bind to what the player actually sees, not to an independently
         * interpolated raw snapshot (TZ 5.5.4). */
        {
            vec3_t angles;
            if (!CL_NetworkGod_ResolveRemote(entnum, origin, angles))
                VectorCopy(cent->current.origin, origin);
        }
        VectorCopy(origin, a->origin);
        VectorAdd(origin, cent->mins, a->mins);
        VectorAdd(origin, cent->maxs, a->maxs);
        /* A zero-sized bbox (no encoded solid) still needs a plausible body
         * volume for the bounds term; use the stock player hull. */
        if (VectorCompare(cent->mins, cent->maxs)) {
            VectorSet(a->mins, origin[0] - 16, origin[1] - 16, origin[2] - 24);
            VectorSet(a->maxs, origin[0] + 16, origin[1] + 16, origin[2] + 32);
        }
        n++;
    }
    q2px_contact_core_set_actors(&cc.core, actors, n);
    q2px_contact_core_observe_actors(&cc.core, actors, n, cls.realtime);
}

void CL_AVFX_Contact_EndServerMessage(void)
{
    uint32_t count, i;
    uint64_t msg_t0;

    if (!cc.message_open)
        return;
    cc.message_open = false;
    msg_t0 = Sys_Microseconds();

    /* Refresh the accepted-resolver evidence of every queued candidate now
     * that the WHOLE message has been parsed.  A blood temp entity is written
     * before the muzzle flash that identifies the weapon, so the sample taken
     * when it was queued could not see the shot that caused it - which is why
     * weapons the predictor does not own produced no enhanced blood at all. */
    {
        uint32_t pending = q2px_contact_core_pending_count(&cc.core);
        for (uint32_t i = 0; i < pending; i++) {
            const float *pos = q2px_contact_core_pending_pos(&cc.core, i);
            q2px_contact_local_source_t local;
            local_contact_source_t src;

            if (!pos)
                continue;
            memset(&local, 0, sizeof(local));
            if (!Q2PROX_DemoVisualActive()
                && CL_ResolveLocalContactSource(pos, &src) && src.found) {
                local.resolver_match = true;
                local.weapon = contact_weapon_from_wsg(src.weapon);
                local.have_start = src.have_start;
                VectorCopy(src.start, local.start);
                VectorCopy(src.forward, local.forward);
                local.age_ms = src.age_ms;
                local.path_distance = src.path_distance;
            }
            q2px_contact_core_set_pending_local(&cc.core, i, &local);
            /* The complete message may have carried the remote muzzle flash
             * AFTER its blood TE. Unknown attribution stays generic rather
             * than discarding a real server hit or inventing its damage. */
            if (!local.resolver_match
                && CL_ResolveServerContactSource(pos, WSG_NONE, &src)
                && src.found)
                q2px_contact_core_set_server_weapon(&cc.core, i,
                    contact_weapon_from_wsg(src.weapon));
        }
    }

    contact_collect_actors();
    q2px_contact_core_end_message(&cc.core);

    count = q2px_contact_core_decision_count(&cc.core);
    for (i = 0; i < count; i++) {
        const q2px_contact_decision_t *dec =
            q2px_contact_core_decision(&cc.core, i);
        switch (dec->policy) {
        case Q2PX_CONTACT_PASS_STOCK:
            /* Unattributed or unsupported: the ORIGINAL stock effect, emitted
             * through the accepted own-hit filter exactly as it would have
             * been, while that filter's message is still open.  For the
             * local player's own hit this is the ONE bounded replay the core
             * allowed for the whole transaction (cl_own_blood 1). */
            CL_Contact_EmitStockBlood(dec->pos, dec->dir,
                                      dec->gib_evidence);
            if (cc.profile && cc.profile->integer) {
                cc.diag.src_stock_replay++;
                if (dec->gib_evidence)
                    cc.diag.src_stock_replay_gib++;
                if (dec->own_hit)
                    cc.diag.src_own_hit_replayed++;
            }
            break;
        case Q2PX_CONTACT_AUGMENT_STOCK:
            CL_Contact_EmitStockBlood(dec->pos, dec->dir,
                                      dec->gib_evidence);
            if (cc.profile && cc.profile->integer) {
                cc.diag.src_stock_replay++;
                if (dec->gib_evidence)
                    cc.diag.src_stock_replay_gib++;
            }
            if (dec->vaporize)
                contact_spawn_vapor(dec->pos, dec, false);
            break;
        case Q2PX_CONTACT_REPLACE_STOCK:
            if (dec->record_is_new)
                contact_present_decision(dec);
            /* A confirmation of an existing provisional upgrades the visuals
             * the Adapter already owns; it never spawns a second contact. */
            break;
        case Q2PX_CONTACT_SUPPRESS_ALL:
            /* The local player's own hit: NOTHING is emitted - no enhanced
             * contact and no stock replay, for TE_BLOOD and TE_MOREBLOOD
             * alike.  Either own blood is hidden (cl_own_blood 0) or this
             * pellet was folded into the transaction's single replay
             * (PO dispatch 2026-08-28 D).  Only the counter moves. */
            if (cc.profile && cc.profile->integer) {
                if (dec->suppress_reason
                    == Q2PX_CONTACT_SUPPRESS_OWN_HIT_COALESCED)
                    cc.diag.src_own_hit_coalesced++;
                else
                    cc.diag.src_own_hit_suppressed++;
            }
            break;
        case Q2PX_CONTACT_VETO_BLOOD:
            /* A MECHANICAL body (flying drones, gear heads): no blood on
             * any channel and no stock replay.  The one bounded response
             * is the existing non-blood debris family (sparks/chips), once
             * per record, from a synthetic receiver at the hit facing the
             * shooter - no trace, no allocation, no new particle kind. */
            if (dec->mechanical_response && dec->material.debris > 0.0f) {
                q2px_stain_receiver_t hit;
                memset(&hit, 0, sizeof(hit));
                hit.kind = Q2PX_STAIN_RECEIVER_SOLID;
                VectorCopy(dec->pos, hit.pos);
                VectorNegate(dec->dir, hit.normal);
                if (VectorNormalize(hit.normal) < 0.001f)
                    VectorSet(hit.normal, 0.0f, 0.0f, 1.0f);
                MakeNormalVectors(hit.normal, hit.axis_u, hit.axis_v);
                contact_spawn_debris(&hit, dec->weapon, dec->seed);
            }
            break;
        }
    }

    /* World marks, now that the whole message - including any muzzle flash
     * the server wrote after its temp entities - has been parsed. */
    for (int m = 0; m < cc.pending_mark_count; m++) {
        contact_resolve_mark(cc.pending_mark[m].wsg, cc.pending_mark[m].pos,
                             cc.pending_mark[m].dir,
                             cc.pending_mark[m].owned, true);
    }
    cc.pending_mark_count = 0;

    /* Corpse releases produced by death evidence in this message. */
    {
        uint32_t releases = q2px_contact_core_release_count(&cc.core);
        for (i = 0; i < releases; i++)
            CL_AVFX_Contact_PresentRelease(
                q2px_contact_core_release(&cc.core, i));
    }
    cc.diag.msg_us_frame += (unsigned)(Sys_Microseconds() - msg_t0);
    cc.diag.msgs_frame++;
}

/* ------------------------------------------------------------------ */
/* Prediction.                                                         */
/* ------------------------------------------------------------------ */

void CL_AVFX_Contact_NotePredicted(const q2px_predicted_contact_t *event)
{
    uint32_t id;

    if (!CL_AVFX_Contact_Enabled() || !event)
        return;
    id = q2px_contact_core_note_predicted(&cc.core, event, cls.realtime);
    if (!id)
        return;

    /* A provisional visual hides latency without claiming authority: an
     * immediate contact decal, and for a visible-actor flesh hit an immediate
     * model-following wound front and spray.  It may reserve budget but never
     * adds a corpse reservoir, proves a death or creates a long-lived pool. */
    {
        q2px_contact_decision_t dec;
        q2px_stain_receiver_t rec;
        float mark_radius = 3.0f;
        const q2px_contact_record_t *r =
            q2px_contact_core_find_record(&cc.core, id);
        if (!r)
            return;

        memset(&dec, 0, sizeof(dec));
        dec.weapon = r->weapon;
        VectorCopy(r->pos, dec.pos);
        VectorCopy(r->dir, dec.dir);
        dec.have_actor = r->have_actor;
        dec.actor_entity = r->actor_entity;
        dec.actor_generation = r->actor_generation;
        dec.seed = r->seed;
        dec.damage_proxy =
            q2px_contact_weapon_profile(r->weapon)->nominal_damage;
        dec.record_id = id;

        if (event->flesh) {
            if (cc.cfg.blood) {
                contact_spawn_wound(&dec);
                contact_spawn_droplets(dec.pos, dec.dir, &dec, 8, 110.0f,
                                       0.5f, false);
            }
        } else {
            float size_scale, alpha, roughness;
            int style = R_AvfxContact_DecalStyleForWeapon((int)r->weapon);
            CL_AVFX_ContactPreset_DecalScales(&size_scale, &alpha, &roughness);
            (void)alpha;
            (void)roughness;
            mark_radius = R_AvfxContact_DecalBaseSize(style) * size_scale
                        * cc.cfg.weapon_decal[r->weapon];
            mark_radius = Q_clipf(mark_radius, 3.0f, 256.0f);
        }
        if (!event->flesh && CL_AVFX_StainReceiver_Resolve(
                       event->pos, event->dir, mark_radius, r->seed,
                       CONTACT_RIGID_RECEIVER_FLAGS, &rec)) {
            vec3_t forward;
            bool have_start;
            float obliqueness;
            VectorSubtract(event->pos, event->start, forward);
            have_start = VectorNormalize(forward) >= 0.01f;
            obliqueness = contact_orient_decal_receiver(
                &rec, event->pos, event->start, forward, have_start,
                mark_radius);
            contact_spawn_decal(&rec, r->weapon, r->seed,
                                cc.cfg.weapon_decal[r->weapon], obliqueness);
        }
    }
}

void CL_AVFX_Contact_NotePredictionResolution(
    const q2px_predicted_contact_key_t *key,
    q2px_prediction_resolution_t resolution,
    const q2px_contact_confirmation_t *confirmation)
{
    if (!CL_AVFX_Contact_Enabled() || !key)
        return;
    q2px_contact_core_note_resolution(&cc.core, key, resolution, confirmation,
                                      cls.realtime);
}

/* ------------------------------------------------------------------ */
/* Corpse release.                                                     */
/* ------------------------------------------------------------------ */

void CL_AVFX_Contact_PresentRelease(const q2px_contact_corpse_release_t *rel)
{
    q2px_stain_receiver_t rec;
    q2px_contact_decision_t dec;
    float reservoir;

    if (!rel)
        return;

    /* The material policy is re-checked at the presentation call site, not
     * only inside the core: a MECHANICAL body never becomes a corpse release
     * (no pool, no drips, no body-shaped vapor), and an UNKNOWN or otherwise
     * release-less policy never creates a persistent corpse pool
     * (PO dispatch 2026-08-28 E; Hard Rule #51 call-site guard). */
    {
        const q2px_contact_material_policy_t mat =
            q2px_contact_material_effective(&rel->material);
        if (mat.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL || !mat.release)
            return;
    }

    memset(&dec, 0, sizeof(dec));
    dec.weapon = rel->weapon;
    dec.seed = rel->seed;
    dec.material = rel->material;
    VectorCopy(rel->origin, dec.pos);
    VectorSet(dec.dir, 0.0f, 0.0f, 1.0f);

    if (rel->vaporize) {
        /* Corpse vapor and corpse blood are independent families.  Factory
         * BFG remains bloodless because its corpse-blood coefficient is zero,
         * not because vaporization suppresses the reservoir. */
        contact_spawn_vapor(rel->origin, &dec, true);
    }

    if (!cc.cfg.blood || !cc.cfg.blood_corpse)
        return;
    if (cc.cfg.corpse_lifetime_ms == 0)
        return;

    reservoir = rel->reservoir;
    if (reservoir <= 0.0f)
        return;

    /* Wound-fed drips to valid nearby receivers, then one organic pool grown
     * through the SHARED receiver Module. */
    /* A body that bled out leaves a POOL, not a coin.  A two-shell kill
     * charges a much smaller reservoir than twenty chaingun rounds, and with
     * the old floor of eighteen units its pool was small enough to read as
     * "shotguns leave nothing". */
    if (CL_AVFX_StainReceiver_Trace(rel->origin,
                                    (const float[3]){ 0, 0, -1 }, 256.0f,
                                    34.0f + reservoir * 0.42f, rel->seed,
                                    Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                    &rec)) {
        /* The trace above already asked for the pool's full radius, so the
         * sheet is drawn at exactly the clip the receiver fitted - scaling it
         * up afterwards is what pushed pools over ledges and through walls.
         * It also creeps outward slowly: a pool spreads, it does not snap. */
        contact_spawn_stain(&rec, CONTACT_STAIN_KIND_POOL, 1.0f, 1.0f,
                            (int)cc.cfg.corpse_lifetime_ms,
                            9000, rel->seed, rel->actor_entity,
                            rel->actor_generation);
        contact_spawn_droplets(rel->origin, (const float[3]){ 0, 0, -1 },
                               &dec, 10, 40.0f, 1.0f, false);
    } else {
        cc.diag.receiver_rejects[rec.reject]++;
    }
}

/* ------------------------------------------------------------------ */
/* Simulation.                                                         */
/* ------------------------------------------------------------------ */

static void contact_step_droplets(float dt)
{
    for (int i = 0; i < CONTACT_DROPLET_POOL; i++) {
        contact_droplet_t *d = &cc.droplets[i];
        float t;

        if (!d->active)
            continue;
        d->age_ms += (int)(dt * 1000.0f);

        if (d->age_ms >= d->flight_ms) {
            /* Arrival.  The receiver was resolved when the arc was fitted, so
             * the mark lands exactly where the curve ends - a drop never
             * simply stops existing in mid-air. */
            if (d->has_land && !d->vapor)
                contact_spawn_stain(&d->land, CONTACT_STAIN_KIND_SPLASH, 0.85f,
                                    0.30f + 0.55f * d->mass,
                                    (int)cc.cfg.surface_lifetime_ms,
                                    1400, d->seed, -1, 0);
            d->active = false;
            cc.droplet_count--;
            continue;
        }

        /* Pure ballistics along the fitted arc: no per-step probe at all. */
        t = (float)d->age_ms * 0.001f;
        VectorCopy(d->pos, d->prev_pos);
        VectorMA(d->origin0, t, d->vel, d->pos);
        d->pos[2] -= 0.5f * d->gravity * t * t;
    }
}

static void contact_step_vapor(float dt)
{
    for (int i = 0; i < CONTACT_VAPOR_POOL; i++) {
        contact_vapor_t *v = &cc.vapor[i];
        int age;
        if (!v->active)
            continue;
        age = cls.realtime - v->birth_ms;
        if (age < 0 || age >= v->life_ms) {
            v->active = false;
            cc.vapor_count--;
            continue;
        }
        if (v->kind != R_AVFX_CONTACT_VAPOR_RESIDUE) {
            VectorMA(v->pos, dt, v->vel, v->pos);
            v->vel[2] *= 1.0f - min(0.6f, dt * 0.55f);
            v->size += dt * 6.0f;
        } else {
            /* Vaporized matter is gas: it lifts and spreads.  Frozen in place
             * at full opacity it reads as a solid object parked in the air. */
            v->pos[2] += dt * 5.0f;
            v->size += dt * 9.0f;
        }
    }
}

static void contact_step_debris(float dt)
{
    for (int i = 0; i < CONTACT_DEBRIS_POOL; i++) {
        contact_debris_t *d = &cc.debris[i];
        int age;
        if (!d->active)
            continue;
        age = cls.realtime - d->birth_ms;
        if (age < 0 || age >= d->life_ms) {
            d->active = false;
            cc.debris_count--;
            continue;
        }
        VectorCopy(d->pos, d->prev_pos);
        VectorMA(d->pos, dt, d->vel, d->pos);
        d->vel[2] -= 800.0f * cc.cfg.debris_gravity * dt;
        VectorScale(d->vel, max(0.0f, 1.0f - dt * 0.65f), d->vel);
    }
}

static void contact_expire_marks(void)
{
    int now = cls.realtime;

    for (int i = 0; i < CONTACT_STAIN_POOL; i++) {
        contact_stain_t *s = &cc.stains[i];
        int age;
        if (!s->active)
            continue;
        age = now - s->birth_ms;
        if (age < 0 || age >= s->life_ms) {
            s->active = false;
            cc.stain_count--;
        }
    }
    for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
        contact_decal_t *d = &cc.decals[i];
        int age;
        if (!d->active)
            continue;
        age = now - d->birth_ms;
        if (age < 0 || age >= d->life_ms) {
            d->active = false;
            cc.decal_count--;
        }
    }
    for (int i = 0; i < CONTACT_WOUND_POOL; i++) {
        contact_wound_t *w = &cc.wounds[i];
        int age;
        if (!w->active)
            continue;
        age = now - w->birth_ms;
        if (age < 0 || age >= w->life_ms
            || w->entity <= 0 || w->entity >= MAX_EDICTS
            || !q2px_contact_wound_record_valid(
                   w->generation, w->model_id,
                   cc.entity_generation[w->entity],
                   (uint32_t)cl_entities[w->entity].current.modelindex,
                   cl_entities[w->entity].current.effects,
                   cl_entities[w->entity].current.renderfx,
                   (int)cc.entity_material_cls[w->entity])) {
            /* Lifetime, generation, model identity AND current host
             * eligibility: a record born under an earlier classification
             * is purged the moment the entity is an item / mechanical. */
            w->active = false;
            cc.wound_count--;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Submission.                                                         */
/* ------------------------------------------------------------------ */

/* Choose the `budget` NEAREST live records of one pool.
 *
 * Order matters for more than looks: the batch downstream is finite, so
 * whatever does not fit is dropped.  Dropping by pool index means the set that
 * survives changes as the camera moves and sheets blink in and out; dropping
 * the FARTHEST is stable under camera motion and is the set a player would
 * choose anyway.  The pool is walked once and a bounded insertion keeps the
 * running nearest set, so this costs O(pool * budget) comparisons at worst and
 * allocates nothing. */
static void contact_pick_nearest(const void *base, size_t stride, int count,
                                 size_t active_offset, size_t pos_offset,
                                 int budget, float max_dist2)
{
    const uint8_t *p = base;
    int n = 0;

    budget = Q_clip(budget, 0, CONTACT_PICK_MAX);
    for (int i = 0; i < count; i++, p += stride) {
        const bool *active = (const bool *)(p + active_offset);
        const float *pos = (const float *)(p + pos_offset);
        float d2;
        int j;

        if (!*active)
            continue;
        d2 = DistanceSquared(pos, cl.refdef.vieworg);
        if (d2 > max_dist2)
            continue;
        if (n == budget && d2 >= cc.pick_dist2[n - 1])
            continue;
        j = (n < budget) ? n++ : budget - 1;
        while (j > 0 && cc.pick_dist2[j - 1] > d2) {
            cc.pick_dist2[j] = cc.pick_dist2[j - 1];
            cc.pick[j] = cc.pick[j - 1];
            j--;
        }
        cc.pick_dist2[j] = d2;
        cc.pick[j] = i;
    }
    cc.pick_count = n;
}

static void contact_submit_frame(void)
{
    r_avfx_contact_frame_t submit;
    color_t blood;
    int now = cls.realtime;
    float max_dist2 = cc.cfg.distance * cc.cfg.distance;
    const bool submit_profile = true;   /* always: the client spike ring */
    const uint64_t submit_t0 = Sys_Microseconds();

    memset(&submit, 0, sizeof(submit));
    contact_blood_rgba(&blood, 1.0f);
    submit.blood = blood;
    if (cc.cfg.blood_scene_reflection) {
        submit.blood_scene_reflection_strength =
            cc.cfg.blood_scene_reflection_strength;
        submit.blood_scene_reflection_quality =
            (float)cc.cfg.blood_scene_reflection_quality;
        submit.blood_reflection_distort = cc.cfg.blood_reflection_distort;
        submit.blood_reflection_distort_speed =
            cc.cfg.blood_reflection_distort_speed;
    }

    for (int i = 0; i < CONTACT_DROPLET_POOL; i++) {
        const contact_droplet_t *d = &cc.droplets[i];
        r_avfx_contact_particle_t *p;
        if (!d->active || submit.particle_count >= R_AVFX_CONTACT_MAX_PARTICLES)
            continue;
        if (DistanceSquared(d->pos, cl.refdef.vieworg) > max_dist2)
            continue;
        p = &submit.particles[submit.particle_count++];
        VectorCopy(d->pos, p->origin);
        VectorCopy(d->prev_pos, p->prev_origin);
        p->size = d->size;
        p->seed = d->seed;
        p->satellites = d->satellites;
        p->kind = d->vapor ? R_AVFX_CONTACT_PARTICLE_VAPOR
                           : R_AVFX_CONTACT_PARTICLE_BLOOD;
        p->fade = 1.0f - (float)d->age_ms / (float)max(1, d->life_ms);
    }

    for (int i = 0; i < CONTACT_DEBRIS_POOL; i++) {
        const contact_debris_t *d = &cc.debris[i];
        r_avfx_contact_particle_t *p;
        int age;
        if (!d->active || submit.particle_count >= R_AVFX_CONTACT_MAX_PARTICLES)
            continue;
        if (DistanceSquared(d->pos, cl.refdef.vieworg) > max_dist2)
            continue;
        age = max(0, now - d->birth_ms);
        p = &submit.particles[submit.particle_count++];
        VectorCopy(d->pos, p->origin);
        VectorCopy(d->prev_pos, p->prev_origin);
        p->size = d->size;
        p->seed = d->seed;
        p->satellites = 0;
        p->kind = R_AVFX_CONTACT_PARTICLE_DEBRIS;
        p->fade = 1.0f - (float)age / (float)max(1, d->life_ms);
    }

    contact_pick_nearest(cc.stains, sizeof(cc.stains[0]), CONTACT_STAIN_POOL,
                         offsetof(contact_stain_t, active),
                         offsetof(contact_stain_t, rec.pos),
                         CONTACT_SUBMIT_STAINS_MAX, max_dist2);
    for (int pick = 0; pick < cc.pick_count; pick++) {
        int i = cc.pick[pick];
        const contact_stain_t *s = &cc.stains[i];
        r_avfx_contact_stain_t *o;
        float age, spread, fade;
        if (submit.stain_count >= R_AVFX_CONTACT_MAX_STAINS)
            break;
        age = (float)(now - s->birth_ms);
        spread = min(1.0f, age / (float)s->spread_ms);
        fade = 1.0f - max(0.0f, (age / (float)s->life_ms - 0.72f) / 0.28f);
        o = &submit.stains[submit.stain_count++];
        VectorCopy(s->rec.pos, o->origin);
        VectorCopy(s->rec.normal, o->normal);
        VectorCopy(s->rec.axis_u, o->axis_u);
        VectorCopy(s->rec.axis_v, o->axis_v);
        for (int j = 0; j < R_AVFX_FAN_N; j++)
            o->fan_extents[j] = max(0.5f, s->rec.extents[j] * s->scale * spread);
        o->rgba = blood;
        o->rgba.u8[3] = (uint8_t)Q_clipf((float)blood.u8[3] * s->alpha * fade,
                                         0.0f, 255.0f);
        o->seed = s->seed;
        o->water_conform = s->rec.water_conform;
        o->wet = (s->rec.kind != Q2PX_STAIN_RECEIVER_SOLID);
        /* A blood film on solid BSP / Surface Materials owns its optional
         * reflection.  On AVFX puddles or real water the underlying liquid is
         * already the reflection owner; replaying contact SSR/model mirrors
         * there would brighten and duplicate the same scene. */
        o->reflection_owner =
            (s->rec.kind == Q2PX_STAIN_RECEIVER_SOLID) &&
            Q2PX_PuddleReflectionReceiverEligible(s->rec.normal);
        o->receiver_kind = (uint8_t)s->rec.kind;
        o->solid_face = s->rec.solid_face;
        o->solid_group = s->rec.solid_group;
        o->solid_gen = s->rec.solid_gen;
        o->drip_count = s->drip_count;
        for (int j = 0; j < s->drip_count; j++)
            VectorCopy(s->drip[j], o->drip[j]);
    }

    contact_pick_nearest(cc.decals, sizeof(cc.decals[0]), CONTACT_DECAL_POOL,
                         offsetof(contact_decal_t, active),
                         offsetof(contact_decal_t, rec.pos),
                         CONTACT_SUBMIT_DECALS_MAX, max_dist2);
    for (int pick = 0; pick < cc.pick_count; pick++) {
        int i = cc.pick[pick];
        const contact_decal_t *d = &cc.decals[i];
        r_avfx_contact_decal_t *o;
        float age, fade;
        if (submit.decal_count >= R_AVFX_CONTACT_MAX_DECALS)
            break;
        age = (float)(now - d->birth_ms);
        /* Wet / specular response ages BEFORE opacity starts to fade. */
        fade = 1.0f - max(0.0f, (age / (float)d->life_ms - 0.80f) / 0.20f);
        o = &submit.decals[submit.decal_count++];
        VectorCopy(d->rec.pos, o->origin);
        VectorCopy(d->rec.normal, o->normal);
        VectorCopy(d->rec.axis_u, o->axis_u);
        VectorCopy(d->rec.axis_v, o->axis_v);
        o->size = d->size;
        o->alpha = d->alpha * fade;
        /* Soot, scorch and blast craters are DRY matter: the wet gloss
         * that suits fresh blood reads as black plastic on a crater -
         * the PO's round-4 marks were glossy pinched blobs, not holes.
         * Only a mark on a wet receiver keeps the sheen. */
        if (!d->wet && d->style >= R_AVFX_CONTACT_DECAL_BLAST_SOOT)
            o->wetness = 0.0f;
        else
            o->wetness = d->wet ? 1.0f
                                : max(0.0f, 1.0f - age / (float)d->life_ms);
        o->roughness = d->roughness;
        o->obliqueness = d->obliqueness;
        o->style = d->style;
        o->seed = d->seed;
        o->merged = d->merged;
        o->water_conform = d->rec.water_conform;
        o->underwater = d->underwater;
        o->solid_face = d->rec.solid_face;
        o->solid_group = d->rec.solid_group;
        o->solid_gen = d->rec.solid_gen;
        for (int j = 0; j < R_AVFX_FAN_N; j++)
            o->fan_extents[j] = d->rec.extents[j];
    }

    for (int i = 0; i < CONTACT_WOUND_POOL; i++) {
        const contact_wound_t *w = &cc.wounds[i];
        const centity_t *cent;
        r_avfx_contact_wound_t *o;
        float age, fade;
        if (!w->active || submit.wound_count >= R_AVFX_CONTACT_MAX_WOUNDS)
            continue;
        cent = &cl_entities[w->entity];
        /* The anchor (mesh/triangle/barycentre) was resolved on ONE model.
         * A slot that now shows another model (item respawn, gib, reuse
         * without a generation bump) must never wear that triangle - a
         * blood wedge on a health pack (PO 2026-08-28 16:10). */
        if ((uint32_t)cent->current.modelindex != w->model_id)
            continue;
        if (DistanceSquared(cent->current.origin, cl.refdef.vieworg) > max_dist2)
            continue;
        age = (float)(now - w->birth_ms);
        fade = 1.0f - max(0.0f, (age / (float)w->life_ms - 0.75f) / 0.25f);
        o = &submit.wounds[submit.wound_count++];
        o->entity_number = w->entity;
        o->model = cl.model_draw[cent->current.modelindex];
        o->frame = cent->current.frame;
        o->oldframe = cent->prev.frame;
        o->backlerp = 1.0f - cl.lerpfrac;
        VectorCopy(cent->current.origin, o->origin);
        VectorCopy(cent->current.angles, o->angles);
        o->anchor = w->anchor;
        o->anchored = w->anchored;
        o->size = w->size;
        o->rgba = blood;
        o->rgba.u8[3] = (uint8_t)Q_clipf((float)blood.u8[3] * w->alpha * fade,
                                         0.0f, 255.0f);
        o->age = age / (float)w->life_ms;
        o->seed = w->seed;
    }

    for (int i = 0; i < CONTACT_VAPOR_POOL; i++) {
        const contact_vapor_t *v = &cc.vapor[i];
        r_avfx_contact_vapor_t *o;
        float age;
        if (!v->active || submit.vapor_count >= R_AVFX_CONTACT_MAX_VAPOR)
            continue;
        if (DistanceSquared(v->pos, cl.refdef.vieworg) > max_dist2)
            continue;
        age = (float)(now - v->birth_ms) / (float)max(1, v->life_ms);
        o = &submit.vapor[submit.vapor_count++];
        VectorCopy(v->pos, o->origin);
        o->size = v->size;
        /* Thins EARLY.  A linear ramp keeps a vaporization cloud at half
         * opacity for half its life, which reads as a solid object hanging in
         * the corridor rather than dissipating gas. */
        o->alpha = v->alpha * (1.0f - age) * (1.0f - age) * (1.0f - 0.35f * age);
        o->age = age;
        o->seed = v->seed;
        o->kind = v->kind;
    }

    R_AvfxContact_Publish(&submit);
    cc.diag.submits++;
    if (submit_profile)
        cc.diag.submit_us = (unsigned)(Sys_Microseconds() - submit_t0);

    /* Stain-drop evidence ring (see the diag comment): a submit that hands
     * the renderer fewer than half the stains of the previous submit while
     * the live pool kept more than half of them. */
    if (cc.diag.last_submitted_stains >= 4
        && (unsigned)submit.stain_count * 2u < cc.diag.last_submitted_stains
        && (unsigned)cc.stain_count * 2u >= cc.diag.last_submitted_stains) {
        const int slot = cc.diag.stain_drop_count < 8
                       ? cc.diag.stain_drop_count++ : 7;
        if (cc.diag.stain_drop_count >= 8 && slot == 7)
            memmove(&cc.diag.stain_drops[0], &cc.diag.stain_drops[1],
                    sizeof(cc.diag.stain_drops[0]) * 7);
        cc.diag.stain_drops[slot].ms = cls.realtime;
        cc.diag.stain_drops[slot].live = (unsigned)cc.stain_count;
        cc.diag.stain_drops[slot].submitted = (unsigned)submit.stain_count;
        cc.diag.stain_drops[slot].prev_submitted = cc.diag.last_submitted_stains;
        cc.diag.stain_drops[slot].picked = (unsigned)cc.pick_count;
    }
    cc.diag.last_submitted_stains = (unsigned)submit.stain_count;
}

/* Surfaces beside an energy ball in flight.  One cadence, two balls, four
 * probes per tick - a wash, not a second effects system. */
static void contact_energy_wash(void)
{
    static const char *k_ball_models[] = {
        "sprites/s_bfg1.sp2", "models/objects/bfg/tris.md2"
    };
    int balls = 0;

    if (!cc.cfg.decals || !cc.cfg.vaporize)
        return;
    if (!cl.frame.valid || !cl.bsp)
        return;
    if (cls.realtime - cc.last_energy_wash_ms < 90)
        return;
    cc.last_energy_wash_ms = cls.realtime;

    for (int i = 0; i < cl.frame.numEntities && balls < 2; i++) {
        int idx = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        const centity_state_t *st = &cl.entityStates[idx];
        const char *model;
        bool is_ball = false;
        local_contact_source_t src;

        if (st->number <= 0 || !st->modelindex)
            continue;
        model = cl.configstrings[cl.csr.models + st->modelindex];
        for (unsigned m = 0; m < q_countof(k_ball_models); m++) {
            if (!Q_stricmp(model, k_ball_models[m])) {
                is_ball = true;
                break;
            }
        }
        if (!is_ball)
            continue;
        /* Only OUR ball scours anything: a shared temp entity is not a
         * licence to mark the level for someone else's shot. */
        if (!CL_ResolveLocalContactSource(st->origin, &src) || !src.found
            || src.weapon != WSG_BFG) {
            continue;
        }
        balls++;

        for (int r = 0; r < 4; r++) {
            static const vec3_t dirs[4] = {
                {  1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
                {  0.0f, 1.0f, 0.0f }, {  0.0f, -1.0f, 0.0f }
            };
            q2px_stain_receiver_t rec;
            uint32_t seed;

            if (cc.probes_used >= cc.cfg.max_collision_probes)
                return;
            cc.probes_used++;
            cc.diag.probes++;
            seed = (uint32_t)st->number * 2654435761u
                 + (uint32_t)cls.realtime / 90u + (uint32_t)r * 7919u;
            if (!CL_AVFX_StainReceiver_Trace(st->origin, dirs[r], 130.0f, 6.0f,
                                             seed,
                                             Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                             &rec)) {
                continue;
            }
            /* PLASTER, not perforation: an energy core passing a wall
             * scours it and knocks dust off it.  Punching bullet holes along
             * the flight is what the PO saw and it was wrong. */
            for (int p = 0; p < 3; p++) {
                contact_vapor_t *v = contact_vapor_alloc();
                float j1 = contact_rand(seed, 0xB10u + (uint32_t)p) - 0.5f;
                float j2 = contact_rand(seed, 0xB20u + (uint32_t)p) - 0.5f;
                if (!v)
                    break;
                memset(v, 0, sizeof(*v));
                v->active = true;
                VectorCopy(rec.pos, v->pos);
                VectorMA(v->pos, 6.0f + 10.0f * (float)p, rec.normal, v->pos);
                VectorMA(v->pos, j1 * 26.0f, rec.axis_u, v->pos);
                VectorMA(v->pos, j2 * 26.0f, rec.axis_v, v->pos);
                VectorScale(rec.normal, 26.0f, v->vel);
                v->vel[2] -= 40.0f;          /* dust falls off the wall */
                v->birth_ms = cls.realtime;
                v->life_ms = 520 + (int)(260.0f * contact_rand(seed,
                                                               0xB30u + (uint32_t)p));
                v->size = 6.0f + 4.0f * (float)p;
                v->alpha = 0.30f;
                v->seed = seed ^ (uint32_t)(p * 7919u);
                v->kind = R_AVFX_CONTACT_VAPOR_SMOKE;
                cc.diag.vapor_spawned++;
            }
        }
    }
}

/* One row per frame whose client-side Contact cost (message path + sim +
 * submit) reached CONTACT_CLIENT_SPIKE_US, kept like the renderer ring: the
 * largest rows survive.  Read with avfx_contact_info after a judder. */
#define CONTACT_CLIENT_SPIKE_US 4000u
static void contact_note_client_frame_(void)
{
    const unsigned total = cc.diag.msg_us_frame + cc.diag.spray_carry_us
                         + cc.diag.sim_us + cc.diag.submit_us;
    int slot = -1;

    cc.diag.client_frames++;
    if (total > cc.diag.client_us_max)
        cc.diag.client_us_max = total;
    if (total >= CONTACT_CLIENT_SPIKE_US) {
        cc.diag.cspike_total++;
        if (cc.diag.cspike_count < (int)q_countof(cc.diag.cspikes)) {
            slot = cc.diag.cspike_count++;
        } else {
            unsigned lowest = ~0u;
            for (int i = 0; i < (int)q_countof(cc.diag.cspikes); i++)
                if (cc.diag.cspikes[i].total_us < lowest) {
                    lowest = cc.diag.cspikes[i].total_us;
                    slot = i;
                }
            if (total <= lowest)
                slot = -1;
        }
    }
    if (slot >= 0) {
        cc.diag.cspikes[slot].ms = (unsigned)cls.realtime;
        cc.diag.cspikes[slot].total_us = total;
        cc.diag.cspikes[slot].msg_us = cc.diag.msg_us_frame;
        cc.diag.cspikes[slot].msgs = cc.diag.msgs_frame;
        cc.diag.cspikes[slot].anchor_us = cc.diag.anchor_us_frame;
        cc.diag.cspikes[slot].anchors = cc.diag.anchors_frame;
        cc.diag.cspikes[slot].droplets =
            cc.diag.droplets_spawned - cc.diag.droplets_frame_base;
        cc.diag.cspikes[slot].sim_us = cc.diag.sim_us;
        cc.diag.cspikes[slot].submit_us = cc.diag.submit_us;
        cc.diag.cspikes[slot].live_stains = (unsigned)cc.stain_count;
        cc.diag.cspikes[slot].spray_us = cc.diag.spray_us_frame;
        cc.diag.cspikes[slot].probes =
            cc.diag.probes - cc.diag.probes_frame_base;
        cc.diag.cspikes[slot].queue = (unsigned)cc.spray_count;
    }
    cc.diag.msg_us_frame = 0;
    cc.diag.msgs_frame = 0;
    cc.diag.spray_us_frame = 0;
    cc.diag.spray_carry_us = 0;
    cc.diag.probes_frame_base = cc.diag.probes;
    cc.diag.anchor_us_frame = 0;
    cc.diag.anchors_frame = 0;
    cc.diag.droplets_frame_base = cc.diag.droplets_spawned;
}

void CL_AVFX_Contact_Frame(void)
{
    int elapsed, steps;
    unsigned t0 = 0;

    if (!cc.initialized)
        return;

    contact_publish_config();

    if (!CL_AVFX_Contact_Enabled()) {
        /* Strict zero work.  One transition clears the pools, then nothing at
         * all runs: no tick, no pool walk, no submit, no counter. */
        if (cc.droplet_count || cc.stain_count || cc.decal_count
            || cc.wound_count || cc.vapor_count || cc.debris_count)
            CL_AVFX_Contact_Reset(CL_AVFX_MasterEnabled()
                                  ? Q2PX_CONTACT_RESET_LAYER_OFF
                                  : Q2PX_CONTACT_RESET_MASTER_OFF);
        return;
    }

    /* Server-time discontinuity.  A demo seek moves playback to a different
     * moment, and every world mark, model wound and target the layer holds
     * belongs to a time that is no longer on screen - seeking backwards would
     * otherwise show marks made later in the demo.  It is detected HERE, from
     * the server frame number the layer already sees, so no protocol or demo
     * source file is involved: time never runs backwards in live play, and a
     * forward jump of this size is not packet loss. */
    /* The discontinuity is a DEMO concept (seek/restart).  In live play the
     * server frame number is monotonic and any forward gap is a stall, not a
     * new moment in time - a stall must never wipe the world's marks
     * (PO 2026-08-28 item 3 guard). */
    if (cl.frame.valid && Q2PROX_DemoVisualActive()) {
        int playback_frame = cl.frame.number;
        /* MVD rebuilds ordinary loopback snapshots with monotonic numbers.
         * Only its recorded source cursor reveals a backwards seek. */
        if (!cls.demo.playback)
            (void)MVD_GetDemoStatus(NULL, NULL, &playback_frame);
        if (cc.have_server_frame
            && (playback_frame < cc.last_server_frame
                || playback_frame - cc.last_server_frame
                   > CONTACT_FRAME_DISCONTINUITY)) {
            cc.last_server_frame = playback_frame;
            CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_DEMO_SEEK);
            return;
        }
        cc.last_server_frame = playback_frame;
        cc.have_server_frame = true;
    }

    elapsed = cls.realtime - cc.last_frame_ms;
    if (elapsed < 0 || elapsed > 1000)
        elapsed = CONTACT_STEP_MS;      /* a stall never becomes a spiral */
    cc.last_frame_ms = cls.realtime;
    cc.accum_ms += elapsed;

    cc.probes_used = 0;
    {
        /* Spray carried over from the previous frames, under THIS frame's
         * probe and time budget. */
        const uint64_t d0 = Sys_Microseconds();
        contact_spray_drain_();
        cc.diag.spray_carry_us = (unsigned)(Sys_Microseconds() - d0);
    }
    t0 = (unsigned)Sys_Microseconds();
    contact_energy_wash();
    steps = 0;
    while (cc.accum_ms >= CONTACT_STEP_MS && steps < CONTACT_MAX_CATCHUP) {
        contact_step_droplets((float)CONTACT_STEP_MS * 0.001f);
        contact_step_vapor((float)CONTACT_STEP_MS * 0.001f);
        contact_step_debris((float)CONTACT_STEP_MS * 0.001f);
        cc.accum_ms -= CONTACT_STEP_MS;
        steps++;
        cc.diag.steps++;
    }
    /* Excess accumulated time is clamped and counted, never carried. */
    if (cc.accum_ms > CONTACT_STEP_MS * CONTACT_MAX_CATCHUP)
        cc.accum_ms = 0;

    contact_expire_marks();
    q2px_contact_core_tick(&cc.core, cls.realtime);

    {
        uint32_t releases = q2px_contact_core_release_count(&cc.core);
        for (uint32_t i = 0; i < releases; i++)
            CL_AVFX_Contact_PresentRelease(
                q2px_contact_core_release(&cc.core, i));
    }

    cc.diag.sim_us = (unsigned)Sys_Microseconds() - t0;

    contact_submit_frame();
    contact_note_client_frame_();
}

/* ------------------------------------------------------------------ */
/* Identity and lifecycle.                                             */
/* ------------------------------------------------------------------ */

void CL_AVFX_Contact_NoteEntityUpdate(int entnum, const void *state_ptr,
                                      bool is_new)
{
    const centity_state_t *state = state_ptr;
    bool bump = false;
    vec3_t origin;

    if (!cc.initialized || entnum <= 0 || entnum >= MAX_EDICTS || !state)
        return;

    VectorCopy(state->origin, origin);

    if (cc.entity_model[entnum] != state->modelindex)
        bump = true;
    else if (state->event == EV_PLAYER_TELEPORT
             || state->event == EV_OTHER_TELEPORT)
        bump = true;
    else if (fabsf(origin[0] - cc.entity_origin[entnum][0]) > 512.0f
          || fabsf(origin[1] - cc.entity_origin[entnum][1]) > 512.0f
          || fabsf(origin[2] - cc.entity_origin[entnum][2]) > 512.0f)
        bump = true;
    else if (is_new && cl.oldframe.valid
             && cc.entity_serverframe[entnum] != cl.oldframe.number)
        bump = true;

    if (bump) {
        uint32_t old = cc.entity_generation[entnum];
        cc.entity_generation[entnum] = old + 1u;
        CL_AVFX_Contact_InvalidateEntity(entnum, old);
    }

    cc.entity_model[entnum] = state->modelindex;
    cc.entity_serverframe[entnum] = cl.frame.number;
    VectorCopy(origin, cc.entity_origin[entnum]);
}

uint32_t CL_AVFX_Contact_EntityGeneration(int entnum)
{
    if (entnum <= 0 || entnum >= MAX_EDICTS)
        return 0;
    return cc.entity_generation[entnum];
}

void CL_AVFX_Contact_InvalidateEntity(int entity_number,
                                      uint32_t old_generation)
{
    if (!cc.initialized)
        return;
    q2px_contact_core_invalidate_entity(&cc.core, entity_number,
                                        old_generation);
    for (int i = 0; i < CONTACT_WOUND_POOL; i++) {
        contact_wound_t *w = &cc.wounds[i];
        if (!w->active || w->entity != entity_number
            || w->generation != old_generation)
            continue;
        w->active = false;
        cc.wound_count--;
    }
    for (int i = 0; i < CONTACT_STAIN_POOL; i++) {
        contact_stain_t *s = &cc.stains[i];
        if (!s->active || s->actor_entity != entity_number
            || s->actor_generation != old_generation)
            continue;
        /* A world pool already on the floor stays: it belongs to the WORLD,
         * not to the entity slot.  Only a corpse-bound emitter is dropped. */
        if (s->kind == CONTACT_STAIN_KIND_POOL) {
            s->actor_entity = -1;
            s->actor_generation = 0;
        }
    }
}

void CL_AVFX_Contact_Reset(q2px_contact_reset_reason_t reason)
{
    if (!cc.initialized)
        return;

    if ((unsigned)reason < Q2PX_CONTACT_RESET_COUNT)
        cc.diag.resets[reason]++;
    cc.diag.last_reset_reason = (int)reason;
    cc.diag.last_reset_ms = cls.realtime;

    memset(cc.droplets, 0, sizeof(cc.droplets));
    cc.spray_count = 0;
    memset(cc.stains, 0, sizeof(cc.stains));
    memset(cc.decals, 0, sizeof(cc.decals));
    memset(cc.wounds, 0, sizeof(cc.wounds));
    memset(cc.vapor, 0, sizeof(cc.vapor));
    memset(cc.debris, 0, sizeof(cc.debris));
    cc.droplet_count = cc.stain_count = cc.decal_count = 0;
    cc.wound_count = cc.vapor_count = cc.debris_count = 0;
    cc.accum_ms = 0;
    cc.probes_used = 0;
    cc.message_open = false;
    CL_ClearServerContactCtx();

    if (reason == Q2PX_CONTACT_RESET_MAP
        || reason == Q2PX_CONTACT_RESET_CONNECT
        || reason == Q2PX_CONTACT_RESET_DISCONNECT
        || reason == Q2PX_CONTACT_RESET_DEMO_SEEK) {
        memset(cc.entity_generation, 0, sizeof(cc.entity_generation));
        memset(cc.entity_model, 0, sizeof(cc.entity_model));
        memset(cc.entity_serverframe, 0, sizeof(cc.entity_serverframe));
        memset(cc.entity_origin, 0, sizeof(cc.entity_origin));
        /* The server-time baseline belongs to the world that just ended. */
        cc.have_server_frame = false;
        cc.last_server_frame = 0;
    }

    q2px_contact_core_reset(&cc.core, reason);
    R_AvfxContact_Reset();
}

/* ------------------------------------------------------------------ */
/* Diagnostics.  Zero cost while off (Hard Rule #37).                  */
/* ------------------------------------------------------------------ */

static void contact_info_f(void)
{
    /* Clock line: the client ring stamps cls.realtime, the renderer ring
     * stamps Sys_Milliseconds, the host_speeds rows have no stamp - this row
     * ties them to the moment of the dump. */
    Com_Printf("avfx_contact_info: now realtime=%ums sys=%ums\n",
               (unsigned)cls.realtime, (unsigned)Sys_Milliseconds());
    const q2px_contact_stats_t *st = q2px_contact_core_stats(&cc.core);

    Com_Printf("avfx_contact_info: enabled=%d master=%d layer=%d quality=%d\n",
               CL_AVFX_Contact_Enabled() ? 1 : 0,
               cc.cfg.master_avfx ? 1 : 0, cc.cfg.layer ? 1 : 0,
               cc.cfg.quality);
    if (!CL_AVFX_Contact_Enabled()) {
        Com_Printf("avfx_contact_info: layer idle - no queues, records, "
                   "pools, probes or submits exist\n");
        /* The zero-work claim covers BOTH halves, so the renderer states its
         * own idleness instead of the client asserting it on its behalf. */
        R_AvfxContact_Info();
        return;
    }
    Com_Printf("avfx_contact_info: queued=%u overflow=%u pass=%u replace=%u "
               "augment=%u own_blood=%u clamped=%u\n",
               st->queued, st->queue_overflow, st->resolved_pass,
               st->resolved_replace, st->resolved_augment,
               st->own_blood_rejected, st->transaction_clamped);
    /* The local player's own hits: refused an enhanced contact (rejected),
     * then hidden entirely, folded into the one replay, or replayed once. */
    Com_Printf("avfx_contact_info: own-hit rejected=%u hidden=%u coalesced=%u "
               "replayed=%u suppress=%u\n",
               st->own_blood_rejected, st->own_hit_suppressed,
               st->own_hit_coalesced, st->own_hit_replayed,
               st->resolved_suppress);
    {
        static const char *const reset_names[Q2PX_CONTACT_RESET_COUNT] = {
            "init", "master_off", "layer_off", "command", "preset_load",
            "map", "connect", "disconnect", "demo_seek"
        };
        unsigned total = 0;
        for (int r = 0; r < Q2PX_CONTACT_RESET_COUNT; r++)
            total += cc.diag.resets[r];
        Com_Printf("avfx_contact_info: resets total=%u", total);
        for (int r = 0; r < Q2PX_CONTACT_RESET_COUNT; r++)
            if (cc.diag.resets[r])
                Com_Printf(" %s=%u", reset_names[r], cc.diag.resets[r]);
        if (total)
            Com_Printf(" last=%s at %ums (now %ums)",
                       reset_names[cc.diag.last_reset_reason
                                   < Q2PX_CONTACT_RESET_COUNT
                                   ? cc.diag.last_reset_reason : 0],
                       cc.diag.last_reset_ms, (unsigned)cls.realtime);
        Com_Printf("\n");
        if (cc.diag.stain_drop_count <= 0) {
            Com_Printf("avfx_contact_info: stain_drops none (no submit handed "
                       "the renderer under half of the previous stains while "
                       "the pool kept them)\n");
        } else {
            for (int i = 0; i < cc.diag.stain_drop_count; i++)
                Com_Printf("avfx_contact_info: stain_drop[%d] at %ums live=%u "
                           "submitted=%u prev=%u picked=%u\n", i,
                           cc.diag.stain_drops[i].ms,
                           cc.diag.stain_drops[i].live,
                           cc.diag.stain_drops[i].submitted,
                           cc.diag.stain_drops[i].prev_submitted,
                           cc.diag.stain_drops[i].picked);
        }
    }
    Com_Printf("avfx_contact_info: provisional admit=%u commit=%u reject=%u "
               "expire=%u reanchor=%u dup_blocked=%u server_only=%u\n",
               st->provisional_admitted, st->provisional_committed,
               st->provisional_rejected, st->provisional_expired,
               st->provisional_reanchored, st->duplicate_commit_blocked,
               st->server_only_committed);
    Com_Printf("avfx_contact_info: records committed=%u provisional=%u "
               "fading=%u evicted=%u targets_evicted=%u identity_rejected=%u\n",
               q2px_contact_core_record_count(&cc.core,
                                              Q2PX_CONTACT_RECORD_COMMITTED),
               q2px_contact_core_record_count(&cc.core,
                                              Q2PX_CONTACT_RECORD_PROVISIONAL),
               q2px_contact_core_record_count(&cc.core,
                                              Q2PX_CONTACT_RECORD_FADING),
               st->records_evicted, st->targets_evicted,
               st->identity_rejected);
    Com_Printf("avfx_contact_info: corpse released=%u denied=%u\n",
               st->corpse_released, st->corpse_denied_no_death);
    /* The resolved family gates and lifetimes, so a "nothing appeared" report
     * can be answered from the diagnostic instead of guessed at: a row here is
     * the value the layer ACTUALLY ran with this frame. */
    Com_Printf("avfx_contact_info: families blood=%d model=%d spray=%d "
               "surface=%d corpse=%d water=%d decals=%d vapor=%d haze=%d\n",
               cc.cfg.blood ? 1 : 0, cc.cfg.blood_model ? 1 : 0,
               cc.cfg.blood_spray ? 1 : 0, cc.cfg.blood_surface ? 1 : 0,
               cc.cfg.blood_corpse ? 1 : 0, cc.cfg.blood_water ? 1 : 0,
               cc.cfg.decals ? 1 : 0, cc.cfg.vaporize ? 1 : 0,
               R_AvfxContact_HeatHazeSupported() ? 1 : 0);
    Com_Printf("avfx_contact_info: lifetimes model=%ums surface=%ums "
               "corpse=%ums decal=%ums residue=%ums smoke=%ums\n",
               cc.cfg.model_lifetime_ms, cc.cfg.surface_lifetime_ms,
               cc.cfg.corpse_lifetime_ms, cc.cfg.decal_lifetime_ms,
               cc.cfg.vapor_residue_lifetime_ms, cc.cfg.vapor_smoke_lifetime_ms);
    Com_Printf("avfx_contact_info: caps targets=%d droplets=%d probes=%d "
               "model=%d surface=%d decals=%d vapor=%d debris=%d\n",
               cc.cfg.max_targets, cc.cfg.max_droplets,
               cc.cfg.max_collision_probes, cc.cfg.max_model_marks,
               cc.cfg.max_surface_blood, cc.cfg.max_decals, cc.cfg.max_vapor,
               cc.cfg.max_debris);
    Com_Printf("avfx_contact_info: live droplets=%d stains=%d decals=%d "
               "wounds=%d vapor=%d debris=%d probes/frame=%d\n",
               cc.droplet_count, cc.stain_count, cc.decal_count,
               cc.wound_count, cc.vapor_count, cc.debris_count,
               cc.probes_used);
    Com_Printf("avfx_contact_info: spawned droplets=%u stains=%u decals=%u "
               "wounds=%u vapor=%u debris=%u merged=%u/%u refused_wounds=%u "
               "confirmed_marks=%u\n",
               cc.diag.droplets_spawned, cc.diag.stains_spawned,
               cc.diag.decals_spawned, cc.diag.wounds_spawned,
               cc.diag.vapor_spawned, cc.diag.debris_spawned,
               cc.diag.stains_merged,
               cc.diag.decals_merged,
               cc.diag.wound_refused, cc.diag.world_impacts);
    Com_Printf("avfx_contact_info: drops landed=%u lost=%u\n",
               cc.diag.droplets_landed, cc.diag.droplets_lost);
    Com_Printf("avfx_contact_info: marks seen=%u attempts=%u unowned=%u "
               "off=%u zero_coeff=%u no_surface=%u placed=%u\n",
               cc.diag.mark_seen,
               cc.diag.mark_attempts, cc.diag.mark_unowned, cc.diag.mark_off,
               cc.diag.mark_zero_coeff, cc.diag.mark_no_surface,
               cc.diag.world_impacts);
    Com_Printf("avfx_contact_info: receiver rejects world=%u sky=%u lava=%u "
               "slime=%u void=%u transparent=%u\n",
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_NO_WORLD],
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_SKY],
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_LAVA],
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_SLIME],
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_VOID],
               cc.diag.receiver_rejects[Q2PX_STAIN_REJECT_TRANSPARENT]);
    Com_Printf("avfx_contact_info: steps=%u probes=%u submits=%u "
               "deadline=%dms rtt=%dms jitter=%dms gate=%d\n",
               cc.diag.steps, cc.diag.probes, cc.diag.submits,
               q2px_contact_core_deadline_ms(&cc.core),
               cc.cfg.effective_rtt_ms, cc.cfg.jitter_presentation_ms,
               cc.cfg.prediction_gate_open ? 1 : 0);
    Com_Printf("avfx_contact_info: client_spikes frames=%u over_%ums=%u "
               "max=%uus (message path + sim + submit, between two renders)\n",
               cc.diag.client_frames, CONTACT_CLIENT_SPIKE_US / 1000u,
               cc.diag.cspike_total, cc.diag.client_us_max);
    for (int i = 0; i < cc.diag.cspike_count; i++) {
        Com_Printf("avfx_contact_info: client_spike[%d] at %ums total=%uus "
                   "msg=%uus/%u spray=%uus probes=%u queue=%u "
                   "anchors=%uus/%u droplets=%u sim=%uus submit=%uus "
                   "stains=%u\n",
                   i, cc.diag.cspikes[i].ms, cc.diag.cspikes[i].total_us,
                   cc.diag.cspikes[i].msg_us, cc.diag.cspikes[i].msgs,
                   cc.diag.cspikes[i].spray_us, cc.diag.cspikes[i].probes,
                   cc.diag.cspikes[i].queue,
                   cc.diag.cspikes[i].anchor_us, cc.diag.cspikes[i].anchors,
                   cc.diag.cspikes[i].droplets, cc.diag.cspikes[i].sim_us,
                   cc.diag.cspikes[i].submit_us,
                   cc.diag.cspikes[i].live_stains);
    }
    Com_Printf("avfx_contact_info: spray queue=%d/%d dropped=%u "
               "budget=%uus/frame\n", cc.spray_count, CONTACT_SPRAY_QUEUE,
               cc.diag.spray_dropped, CONTACT_SPRAY_BUDGET_US);
    if (cc.profile && cc.profile->integer) {
        Com_Printf("avfx_contact_info: sim=%uus submit=%uus\n",
                   cc.diag.sim_us, cc.diag.submit_us);
        /* Producer attribution (counted only while the profile is on): the
         * Contact families are the layer's own spawns, stock_replay is what
         * was handed back to the stock tent.c visuals, and the own-hit rows
         * are the local player's hits that emitted nothing. */
        Com_Printf("avfx_contact_info: sources contact_droplets=%u "
                   "contact_debris=%u contact_vapor=%u stock_replay=%u "
                   "stock_replay_gib=%u own_hit_replayed=%u "
                   "own_hit_suppressed=%u own_hit_coalesced=%u\n",
                   cc.diag.droplets_spawned, cc.diag.debris_spawned,
                   cc.diag.vapor_spawned, cc.diag.src_stock_replay,
                   cc.diag.src_stock_replay_gib, cc.diag.src_own_hit_replayed,
                   cc.diag.src_own_hit_suppressed,
                   cc.diag.src_own_hit_coalesced);
    }
    R_AvfxContact_Info();
}

/* ------------------------------------------------------------------ */
/* Read-only observation of the accepted network layers.               */
/* ------------------------------------------------------------------ */

void CL_AVFX_Contact_ReadNetworkTiming(int *effective_rtt_ms,
                                       int *jitter_presentation_ms)
{
    int rtt = 0;
    int jitter = 0;

    /* Network God is the SINGLE network-intelligence owner.  Mode 0 keeps its
     * accepted zero-work contract, so the snapshot getter is not called merely
     * to emulate metrics: the cheap mode check decides first (TZ 5.5.4). */
    if (CL_NetworkGod_Active()) {
        network_god_snapshot_t snap;
        if (CL_NetworkGod_GetSnapshot(&snap)) {
            /* `effective_current_ms` ALREADY contains any Ping Adaptation
             * delay.  Adding `ping_adapt_effective_ms` here would count the
             * injected delay twice (TZ 5.5.3). */
            rtt = snap.effective_current_ms;
            jitter = snap.jitter_presentation_ms;
        }
    }
    if (rtt <= 0)
        rtt = cls.measure.ping;     /* also already effective, never doubled */
    if (rtt < 0)
        rtt = 0;
    if (jitter < 0)
        jitter = 0;

    if (effective_rtt_ms)
        *effective_rtt_ms = rtt;
    if (jitter_presentation_ms)
        *jitter_presentation_ms = jitter;
}

uint32_t CL_AVFX_Contact_ConnectionGeneration(void)
{
    /* One identity per netchan.  A reconnect, a map change that re-establishes
     * the channel or a demo restart all produce a new value, and the core then
     * starts from nothing (Hard Rule #46 lifecycle). */
    if (CL_NetworkGod_Active()) {
        network_god_snapshot_t snap;
        if (CL_NetworkGod_GetSnapshot(&snap) && snap.generation)
            return snap.generation;
    }
    return (uint32_t)cls.connect_count;
}

void CL_AVFX_Contact_Init(void)
{
    if (cc.initialized)
        return;
    memset(&cc, 0, sizeof(cc));
    cc.initialized = true;

    CL_AVFX_ContactPreset_Register();
    CL_AVFX_ContactPreset_RegisterCommands();

    /* Session-only, default 0, classified in the shared registry.  Nothing
     * they gate runs while they are off. */
    cc.debug = Cvar_Get("cl_avfx_contact_debug", "0", 0);
    cc.profile = Cvar_Get("cl_avfx_contact_profile", "0", 0);

    Cmd_AddCommand("avfx_contact_info", contact_info_f);
    CL_AVFX_Contact_RegisterFixture();

    q2px_contact_core_reset(&cc.core, Q2PX_CONTACT_RESET_INIT);
    q2px_contact_core_set_own_blood_fn(&cc.core, contact_own_blood, NULL);
}

void CL_AVFX_Contact_Shutdown(void)
{
    if (!cc.initialized)
        return;
    Cmd_RemoveCommand("avfx_contact_info");
    cc.initialized = false;
}

/* ------------------------------------------------------------------ */
/* Internal accessors used by the fixture translation unit.            */
/* ------------------------------------------------------------------ */

q2px_contact_core_t *CL_AVFX_Contact_CoreForFixture(void)
{
    return &cc.core;
}

/* Fixture only: drains the spray queue completely, outside the per-frame
 * probe and time budgets, so a case that fires several messages inside one
 * client frame sees every drop it asked for immediately and never inherits
 * a carried-over spray from the previous message. */
void CL_AVFX_Contact_FlushSprayForFixture(void)
{
    int guard = 0;
    while (cc.spray_count > 0 && guard++ < 4096) {
        cc.probes_used = 0;
        cc.diag.spray_us_frame = 0;
        contact_spray_drain_();
    }
}

const q2px_contact_config_t *CL_AVFX_Contact_ConfigForFixture(void)
{
    return &cc.cfg;
}

void CL_AVFX_Contact_PoolCountsForFixture(int *droplets, int *stains,
                                          int *decals, int *wounds,
                                          int *vapor)
{
    if (droplets) *droplets = cc.droplet_count;
    if (stains)   *stains   = cc.stain_count;
    if (decals)   *decals   = cc.decal_count;
    if (wounds)   *wounds   = cc.wound_count;
    if (vapor)    *vapor    = cc.vapor_count;
}

int CL_AVFX_Contact_DebrisCountForFixture(void)
{
    return cc.debris_count;
}

bool CL_AVFX_Contact_NewestDecalForFixture(int *style, float *size,
                                           float *drawn_radius)
{
    const contact_decal_t *newest = NULL;

    for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
        const contact_decal_t *d = &cc.decals[i];
        if (!d->active)
            continue;
        if (!newest || d->birth_ms > newest->birth_ms)
            newest = d;
    }
    if (!newest)
        return false;
    if (style)
        *style = newest->style;
    if (size)
        *size = newest->size;
    if (drawn_radius) {
        /* Exactly what the backend will draw: the fan clipped to the mark. */
        float r = 0.0f;
        for (int i = 0; i < R_AVFX_FAN_N; i++)
            r = max(r, min(newest->rec.extents[i], newest->size));
        *drawn_radius = r;
    }
    return true;
}

bool CL_AVFX_Contact_NewestDecalReceiverForFixture(
    q2px_contact_decal_receiver_fixture_t *out)
{
    const contact_decal_t *newest = NULL;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
        const contact_decal_t *d = &cc.decals[i];
        if (!d->active)
            continue;
        if (!newest || d->birth_ms > newest->birth_ms)
            newest = d;
    }
    if (!newest)
        return false;
    out->kind = newest->rec.kind;
    out->water_conform = newest->rec.water_conform;
    VectorCopy(newest->rec.pos, out->pos);
    return true;
}

bool CL_AVFX_Contact_DecalSummaryForFixture(
    int main_style, q2px_contact_decal_summary_fixture_t *out)
{
    const contact_decal_t *main = NULL;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
        const contact_decal_t *d = &cc.decals[i];
        if (!d->active)
            continue;
        out->total++;
        if (d->style == R_AVFX_CONTACT_DECAL_PUNCTURE)
            out->puncture_count++;
        if (d->style != main_style)
            continue;
        out->main_count++;
        if (!main || d->size > main->size)
            main = d;
    }
    if (!main)
        return false;

    out->main_size = main->size;
    out->min_extent = main->rec.extents[0];
    out->max_extent = main->rec.extents[0];
    for (int k = 0; k < R_AVFX_FAN_N; k++) {
        float e = min(main->rec.extents[k], main->size);
        out->min_extent = min(out->min_extent, e);
        out->max_extent = max(out->max_extent, e);
        out->mean_extent += e;
    }
    out->mean_extent /= (float)R_AVFX_FAN_N;
    return true;
}

bool CL_AVFX_Contact_ExplosiveEdgeClipForFixture(
    q2px_contact_edge_clip_fixture_t *out)
{
    static const q2px_contact_weapon_t weapons[] = {
        Q2PX_CW_GRENADELAUNCHER, Q2PX_CW_ROCKETLAUNCHER, Q2PX_CW_BFG
    };
    q2px_stain_receiver_t rec;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    memset(&rec, 0, sizeof(rec));
    rec.solid_face = -1;
    rec.solid_group = -1;
    rec.kind = Q2PX_STAIN_RECEIVER_SOLID;
    VectorSet(rec.normal, 0.0f, 0.0f, 1.0f);
    VectorSet(rec.axis_u, 1.0f, 0.0f, 0.0f);
    VectorSet(rec.axis_v, 0.0f, 1.0f, 0.0f);
    for (int k = 0; k < R_AVFX_FAN_N; k++) {
        /* Alternating short rays model an impact beside a ledge/corner. */
        rec.extents[k] = 3.0f + (float)(k % 3) * 2.0f;
        out->largest_input_extent = max(out->largest_input_extent,
                                        rec.extents[k]);
    }

    for (unsigned w = 0; w < q_countof(weapons); w++) {
        int style = R_AvfxContact_DecalStyleForWeapon((int)weapons[w]);
        const contact_decal_t *spawned = NULL;
        VectorSet(rec.pos, (float)w * 256.0f, 0.0f, 0.0f);
        contact_spawn_decal(&rec, weapons[w], 0xED6Eu + w,
                            cc.cfg.weapon_decal[weapons[w]], 0.0f);
        for (int i = 0; i < CONTACT_DECAL_POOL; i++) {
            const contact_decal_t *d = &cc.decals[i];
            if (d->active && d->style == style
                && Distance(d->rec.pos, rec.pos) < 0.01f) {
                spawned = d;
                break;
            }
        }
        if (!spawned)
            continue;
        for (int k = 0; k < R_AVFX_FAN_N; k++) {
            out->checked_rays++;
            out->largest_stored_extent = max(out->largest_stored_extent,
                                             spawned->rec.extents[k]);
            if (spawned->rec.extents[k] > rec.extents[k] + 0.001f)
                out->escaped_rays++;
        }
    }
    return out->checked_rays == (int)(q_countof(weapons) * R_AVFX_FAN_N);
}

bool CL_AVFX_Contact_PoolRetentionForFixture(
    q2px_contact_pool_retention_fixture_t *out)
{
    const uint32_t stain_landmark_seed = 0x51a10001u;
    const uint32_t stain_trivial_seed  = 0x51a10002u;
    const uint32_t decal_landmark_seed = 0xdecaf001u;
    const uint32_t decal_trivial_seed  = 0xdecaf002u;
    contact_stain_t *new_stain;
    contact_decal_t *new_decal;
    int now = cls.realtime;
    int stain_limit, decal_limit;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    stain_limit = min(cc.cfg.max_surface_blood, CONTACT_STAIN_POOL);
    decal_limit = min(cc.cfg.max_decals, CONTACT_DECAL_POOL);
    out->stain_limit = stain_limit;
    out->decal_limit = decal_limit;
    if (stain_limit < 3 || decal_limit < 3)
        return false;

    memset(cc.stains, 0, sizeof(cc.stains));
    for (int i = 0; i < stain_limit; i++) {
        contact_stain_t *s = &cc.stains[i];
        s->active = true;
        s->birth_ms = now - 3000 + i;
        s->life_ms = 600000;
        s->spread_ms = 1;
        s->alpha = 0.35f;
        s->scale = 1.0f;
        s->kind = CONTACT_STAIN_KIND_SPLASH;
        s->seed = 0x51a11000u + (uint32_t)i;
        VectorSet(s->rec.normal, 0.0f, 0.0f, 1.0f);
        for (int k = 0; k < R_AVFX_FAN_N; k++)
            s->rec.extents[k] = 4.0f;
    }
    /* Old and meaningful: a large, opaque, heavily-fed corpse pool. */
    cc.stains[0].birth_ms = now - 5000;
    cc.stains[0].alpha = 1.0f;
    cc.stains[0].kind = CONTACT_STAIN_KIND_POOL;
    cc.stains[0].merged = 32;
    cc.stains[0].seed = stain_landmark_seed;
    for (int k = 0; k < R_AVFX_FAN_N; k++)
        cc.stains[0].rec.extents[k] = 46.0f;
    /* Newer but disposable: the weakest single landing splat. */
    cc.stains[1].birth_ms = now - 4000;
    cc.stains[1].alpha = 0.05f;
    cc.stains[1].seed = stain_trivial_seed;
    for (int k = 0; k < R_AVFX_FAN_N; k++)
        cc.stains[1].rec.extents[k] = 1.0f;
    cc.stain_count = stain_limit;

    new_stain = contact_stain_alloc();
    out->stain_slot_allocated = new_stain != NULL;
    out->stain_landmark_survived =
        new_stain != &cc.stains[0]
        && cc.stains[0].seed == stain_landmark_seed;
    out->stain_trivial_evicted = new_stain == &cc.stains[1];

    memset(cc.decals, 0, sizeof(cc.decals));
    for (int i = 0; i < decal_limit; i++) {
        contact_decal_t *d = &cc.decals[i];
        d->active = true;
        d->birth_ms = now - 3000 + i;
        d->life_ms = 900000;
        d->size = 5.0f;
        d->alpha = 0.40f;
        d->style = R_AVFX_CONTACT_DECAL_PUNCTURE;
        d->seed = 0xdecaa000u + (uint32_t)i;
    }
    /* Old and meaningful: a large rocket crater. */
    cc.decals[0].birth_ms = now - 5000;
    cc.decals[0].size = 86.0f;
    cc.decals[0].alpha = 1.0f;
    cc.decals[0].style = R_AVFX_CONTACT_DECAL_SCORCH;
    cc.decals[0].merged = 2;
    cc.decals[0].seed = decal_landmark_seed;
    /* Newer but disposable: a tiny low-alpha bullet chip. */
    cc.decals[1].birth_ms = now - 4000;
    cc.decals[1].size = 1.0f;
    cc.decals[1].alpha = 0.05f;
    cc.decals[1].seed = decal_trivial_seed;
    cc.decal_count = decal_limit;

    new_decal = contact_decal_alloc();
    out->decal_slot_allocated = new_decal != NULL;
    out->decal_landmark_survived =
        new_decal != &cc.decals[0]
        && cc.decals[0].seed == decal_landmark_seed;
    out->decal_trivial_evicted = new_decal == &cc.decals[1];
    return true;
}

float CL_AVFX_Contact_MaxDistanceForFixture(void)
{
    return cc.cfg.distance;
}

/* The physical base draw of an actor claims wound ownership; every other
 * render entity (highlight, shell, linked model, powerscreen, reflection
 * copy) carries 0.  Only a collected, wound-eligible actor is an owner, so
 * a pickup or a mechanical body never names itself (Codex 2026-08-29 1.4). */
int CL_Contact_WoundOwnerForBaseDraw(int entnum)
{
    const centity_t *cent;
    if (!cc.initialized || entnum <= 0 || entnum >= MAX_EDICTS)
        return 0;
    cent = &cl_entities[entnum];
    if (!q2px_contact_wound_host_eligible(cent->current.modelindex != 0,
                                          cent->current.effects,
                                          cent->current.renderfx,
                                          (int)cc.entity_material_cls[entnum]))
        return 0;
    return entnum;
}
