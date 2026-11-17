/*
 * avfx_contact_core.h -- Q2PRO-X 1.6 AVFX Player Contact Effects pure core.
 *
 * Engine-free by construction: no client.h, no cvars, no filesystem, no GL,
 * no wall clock.  Every input is supplied by the client Adapter
 * (src/client/avfx_contact.c) and every decision is returned as data.  The
 * standalone behavioural test compiles this exact production translation unit.
 *
 * Owns (TZ 2026-08-25 section 4.1):
 *   - the per-server-message contact transaction and its ordering;
 *   - local-source evidence correlation and the fixed confidence policy;
 *   - the damage proxy, burst window and sustained-fire accumulator;
 *   - one exactly-once event ledger keyed by the predicted-contact key;
 *   - predicted/committed reconciliation, deadlines and re-anchoring;
 *   - per-target wound / reservoir accounting and death evidence;
 *   - deterministic quotas and eviction;
 *   - deterministic seeds.
 *
 * Does NOT own: prediction itself (Ghost), network intelligence (Network God),
 * local view correction (LagHax), receiver geometry, particles or drawing.
 */

#ifndef Q2PROX_AVFX_CONTACT_CORE_H
#define Q2PROX_AVFX_CONTACT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* Fixed capacities.  Nothing in this core allocates.                  */
/* ------------------------------------------------------------------ */

#define Q2PX_CONTACT_QUEUE_MAX        64   /* TZ 5.1 candidates per message  */
#define Q2PX_CONTACT_ACTOR_MAX        64   /* visible actor candidates        */
#define Q2PX_CONTACT_TARGET_MAX       64   /* TZ 8.3 cl_avfx_contact_max_targets ceiling */
#define Q2PX_CONTACT_RECORD_MAX      192   /* event ledger slots              */
#define Q2PX_CONTACT_DECISION_MAX    Q2PX_CONTACT_QUEUE_MAX

/* TZ 5.4 windows. */
#define Q2PX_CONTACT_BURST_WINDOW_MS       240u
#define Q2PX_CONTACT_SUSTAINED_DECAY_MS    700u
/* Sustained-fire accumulator gain per correlated AUTOMATIC contact.  A single
 * rocket contact adds nothing, so one explosion can never masquerade as a
 * chaingun-duration stream (TZ 5.4). */
#define Q2PX_CONTACT_SUSTAINED_GAIN        0.25f

/* TZ 5.4 — one transaction is clamped BEFORE any record is spawned, so a
 * malicious or pathological packet cannot exceed the active quality budget. */
#define Q2PX_CONTACT_ACCEPT_LOW             8
#define Q2PX_CONTACT_ACCEPT_BASIC          12
#define Q2PX_CONTACT_ACCEPT_HIGH           16
#define Q2PX_CONTACT_ACCEPT_EXTRA          24

/* TZ 6.4 death evidence. */
#define Q2PX_CONTACT_PLAYER_DEATH_FRAME_FIRST 178
#define Q2PX_CONTACT_PLAYER_DEATH_FRAME_LAST  197
/* Confirmed damage that turns a disappearance into a locally confirmed lethal
 * sequence rather than a plain PVS loss, and the window it must fall inside. */
#define Q2PX_CONTACT_LETHAL_DAMAGE        100.0f
#define Q2PX_CONTACT_LETHAL_WINDOW_MS     1000u

/* TZ 5.2 fixed confidence contributions.  Not user-tunable. */
#define Q2PX_CONTACT_SCORE_RESOLVER        0.55f
#define Q2PX_CONTACT_SCORE_DAMAGE_DEALT    0.30f
#define Q2PX_CONTACT_SCORE_ACTOR_BOUNDS    0.20f
#define Q2PX_CONTACT_SCORE_PATH_AGREE      0.15f
#define Q2PX_CONTACT_SCORE_THRESHOLD       0.70f
#define Q2PX_CONTACT_BOUNDS_EXPAND_WU      12.0f
#define Q2PX_CONTACT_PATH_TOLERANCE_WU     24.0f

/* TZ 5.5.2 provisional reconciliation tolerances. */
#define Q2PX_CONTACT_REANCHOR_WU           24.0f
#define Q2PX_CONTACT_REANCHOR_MS           50u
#define Q2PX_CONTACT_FADE_MIN_MS           80u
#define Q2PX_CONTACT_FADE_MAX_MS          150u

/* TZ 5.5.3 reconciliation deadline clamp. */
#define Q2PX_CONTACT_DEADLINE_BASE_MS     250
#define Q2PX_CONTACT_DEADLINE_MIN_MS      300
#define Q2PX_CONTACT_DEADLINE_MAX_MS     2000

/* TZ 5.4 damage proxy clamp on a correlated TE_DAMAGE_DEALT amount. */
#define Q2PX_CONTACT_DAMAGE_MIN            1
#define Q2PX_CONTACT_DAMAGE_MAX          200

/* ------------------------------------------------------------------ */
/* Weapon identity.                                                    */
/* ------------------------------------------------------------------ */

/* Engine-free mirror of the accepted weapon_sound_group_t combat groups plus
 * the explicit `generic` fallback.  The Adapter owns the WSG -> this mapping;
 * tools/check_avfx_contact_contract.py proves every accepted combat group maps
 * exactly once and that no id is duplicated or silently falls through. */
typedef enum {
    Q2PX_CW_GENERIC = 0,
    Q2PX_CW_BLASTER,
    Q2PX_CW_SHOTGUN,
    Q2PX_CW_SUPERSHOTGUN,
    Q2PX_CW_MACHINEGUN,
    Q2PX_CW_CHAINGUN,
    Q2PX_CW_HANDGRENADE,
    Q2PX_CW_GRENADELAUNCHER,
    Q2PX_CW_ROCKETLAUNCHER,
    Q2PX_CW_HYPERBLASTER,
    Q2PX_CW_RAILGUN,
    Q2PX_CW_BFG,
    Q2PX_CW_COUNT
} q2px_contact_weapon_t;

/* Immutable Factory profile for one weapon id (TZ 8.4 table).  The live cvar
 * values multiply these; the shape of the table itself is fixed. */
typedef struct {
    const char *id;              /* exact cvar infix, lowercase, no spaces */
    float       live_blood;      /* Factory default coefficient  */
    float       corpse_blood;
    float       decal;
    bool        vaporize;
    float       nominal_damage;  /* proxy weight when no TE_DAMAGE_DEALT      */
    bool        automatic;       /* sustained-fire capable hitscan automatic  */
} q2px_contact_weapon_profile_t;

const q2px_contact_weapon_profile_t *
q2px_contact_weapon_profile(q2px_contact_weapon_t weapon);

/* ------------------------------------------------------------------ */
/* Prediction identity (TZ 5.5.1).  Declared before the transaction     */
/* inputs because a queued event carries the matcher's typed verdict.   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t connection_generation;
    uint32_t command_number;
    uint32_t shot_sequence;
    uint16_t subimpact;                 /* pellet / splash target / impact  */
    uint8_t  weapon_group;              /* q2px_contact_weapon_t            */
} q2px_predicted_contact_key_t;

typedef enum {
    Q2PX_PREDICTION_UNMATCHED = 0,
    Q2PX_PREDICTION_MATCHED_PREDICTED,
    Q2PX_PREDICTION_MATCHED_SERVER_ONLY,
    Q2PX_PREDICTION_REJECTED
} q2px_prediction_resolution_t;

/* ------------------------------------------------------------------ */
/* Transaction inputs.                                                 */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_CONTACT_TE_BLOOD = 0,
    Q2PX_CONTACT_TE_MOREBLOOD
} q2px_contact_te_kind_t;

/* The accepted local fire-context resolver result for ONE event, produced by
 * the existing tent.c resolvers through `CL_ResolveLocalContactSource()`.  The
 * core never runs a second distance/time matcher (TZ 3.1, 5.5.1). */
typedef struct {
    bool                  resolver_match;
    q2px_contact_weapon_t weapon;
    bool                  have_start;
    float                 start[3];
    float                 forward[3];
    uint32_t              age_ms;      /* age of the winning fire context */
    float                 path_distance;/* winner's |pos - start|         */
} q2px_contact_local_source_t;

typedef struct {
    q2px_contact_te_kind_t kind;
    float pos[3];
    float dir[3];
    /* True when the existing own-hit classifier already says the LOCAL player
     * is the victim.  Such an event never enters Player Contact state
     * (TZ 5.2.5).  When it is false the core additionally ASKS the installed
     * classifier at resolution time, because the accepted own-hit verdict only
     * becomes reliable once the whole outer message has supplied its health
     * and origin evidence. */
    bool  own_blood;
    /* Accepted-resolver evidence sampled at queue time. */
    q2px_contact_local_source_t local;
    /* Decoded server blood is authoritative even without a LOCAL shooter.
     * The optional observed weapon is presentation evidence, not ownership or
     * a prediction key. Unknown weapons retain the generic profile. */
    bool server_confirmed;
    q2px_contact_weapon_t server_weapon;
    /* One typed answer from the single Ghost reconciliation Interface.  The
     * core never reconstructs a shot: it only consumes this verdict. */
    bool                         have_prediction;
    q2px_predicted_contact_key_t prediction_key;
    q2px_prediction_resolution_t prediction_resolution;
} q2px_contact_te_t;

/* ------------------------------------------------------------------ */
/* Actor material / biology policy (dispatch 2026-08-28 E).            */
/* ------------------------------------------------------------------ */

/* The ONE authoritative tissue class of a visible actor.  Resolved by the
 * client-local exact-model registry (avfx_contact_material.h) and carried
 * through every Contact producer; no event, wound, stain or corpse path may
 * run its own model-name check.  Zero is deliberately UNKNOWN so a forgotten
 * classification can never read as biological. */
typedef enum {
    Q2PX_CONTACT_MATERIAL_UNKNOWN = 0,
    Q2PX_CONTACT_MATERIAL_ORGANIC,
    Q2PX_CONTACT_MATERIAL_MECHANICAL,
    Q2PX_CONTACT_MATERIAL_MIXED,
    Q2PX_CONTACT_MATERIAL_COUNT
} q2px_contact_material_class_t;

/* The response policy attached to one class decision.  MECHANICAL is a hard
 * veto: the core forces every blood field of a MECHANICAL policy to zero no
 * matter what the registry or an Adapter supplied. */
typedef struct {
    q2px_contact_material_class_t cls;
    float blood;               /* 0..1 blood coefficient (MECHANICAL: 0)  */
    float debris;              /* 0..1 non-blood spark/debris coefficient */
    bool  wounds;              /* animated model wounds allowed           */
    bool  stains;              /* persistent surface stains allowed       */
    bool  reservoir;           /* corpse blood reservoir may accumulate   */
    bool  release;             /* corpse release / pool may be presented  */
} q2px_contact_material_policy_t;

/* One visible actor candidate from the received snapshot (TZ 5.2.4). */
typedef struct {
    int      entity_number;
    uint32_t generation;       /* client generation for this entity slot */
    float    origin[3];
    float    mins[3];          /* absolute world-space bounds            */
    float    maxs[3];
    bool     is_local_player;
    bool     alive;            /* not yet proven dead                    */
    int      frame;            /* current animation frame                */
    uint32_t model_id;         /* stable model identity                  */
    bool     base_player_model;/* base player model => frames 178..197   */
    bool     have_death_frames;/* known base-monster death-frame table   */
    int      death_frame_first;
    int      death_frame_last;
    /* Resolved by the Adapter from the material registry (players through
     * the player identity path).  A zeroed policy is UNKNOWN. */
    q2px_contact_material_policy_t material;
} q2px_contact_actor_t;

/* ------------------------------------------------------------------ */
/* Prediction admission and confirmation (TZ 5.5.1).                   */
/* ------------------------------------------------------------------ */

/* One predicted local weapon contact published by the Ghost reconciliation
 * Interface at prediction time.  Provisional by definition. */
typedef struct {
    q2px_predicted_contact_key_t key;
    float    pos[3];
    float    dir[3];
    float    start[3];
    bool     flesh;                     /* predicted visible-actor flesh hit */
    bool     have_actor;
    int      actor_entity;
    uint32_t actor_generation;
    uint32_t admit_ms;
} q2px_predicted_contact_t;

/* Server confirmation of an earlier predicted contact. */
typedef struct {
    float    pos[3];
    float    dir[3];
    bool     have_actor;
    int      actor_entity;
    uint32_t actor_generation;
    bool     damage_dealt_seen;
    int      damage_dealt_amount;
} q2px_contact_confirmation_t;

/* ------------------------------------------------------------------ */
/* Reset reasons (TZ 11.2).                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_CONTACT_RESET_INIT = 0,
    Q2PX_CONTACT_RESET_MASTER_OFF,
    Q2PX_CONTACT_RESET_LAYER_OFF,
    Q2PX_CONTACT_RESET_COMMAND,
    Q2PX_CONTACT_RESET_PRESET_LOAD,
    Q2PX_CONTACT_RESET_MAP,
    Q2PX_CONTACT_RESET_CONNECT,
    Q2PX_CONTACT_RESET_DISCONNECT,
    Q2PX_CONTACT_RESET_DEMO_SEEK,
    Q2PX_CONTACT_RESET_COUNT
} q2px_contact_reset_reason_t;

/* ------------------------------------------------------------------ */
/* Per-frame configuration snapshot supplied by the Adapter.           */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_CONTACT_LIVE_MP = 0,
    Q2PX_CONTACT_LIVE_SP,
    Q2PX_CONTACT_DEMO
} q2px_contact_mode_t;

typedef struct {
    bool  master_avfx;           /* cl_avfx                                  */
    bool  layer;                 /* cl_avfx_contact                          */
    bool source_player, source_demos, source_monsters, source_multiplayer;
    q2px_contact_mode_t mode;
    int   quality;               /* 0 Low .. 3 Extra                         */
    float lod;                   /* 0.25 .. 2.00                             */
    float distance;              /* max submit distance, wu                  */

    bool  blood;                 /* family masters                           */
    bool  blood_model;
    bool  blood_spray;
    bool  blood_surface;
    bool  blood_corpse;
    bool  blood_water;
    bool  decals;
    bool  debris;
    bool  vaporize;

    float debris_amount;
    float debris_size;
    float debris_gravity;
    uint32_t debris_lifetime_ms;

    bool  blood_scene_reflection;
    float blood_scene_reflection_strength;
    int   blood_scene_reflection_quality;
    bool  blood_model_reflection;
    float blood_model_reflection_strength;
    int   blood_model_reflection_quality;
    float blood_reflection_distort;
    float blood_reflection_distort_speed;

    float blood_amount;
    float blood_sustained;
    float corpse_flow;

    uint32_t model_lifetime_ms;
    uint32_t surface_lifetime_ms;
    uint32_t corpse_lifetime_ms;
    uint32_t decal_lifetime_ms;
    uint32_t vapor_residue_lifetime_ms;
    uint32_t vapor_smoke_lifetime_ms;

    int   max_targets;           /* effective (user cap vs tier ceiling)     */
    int   max_model_marks;
    int   max_surface_blood;
    int   max_decals;
    int   max_vapor;
    int   max_debris;
    int   max_droplets;
    int   max_collision_probes;

    /* Per-weapon live coefficients, already resolved from cvars. */
    bool  weapon_enable[Q2PX_CW_COUNT];
    float weapon_live_blood[Q2PX_CW_COUNT];
    float weapon_corpse_blood[Q2PX_CW_COUNT];
    float weapon_decal[Q2PX_CW_COUNT];
    float weapon_debris[Q2PX_CW_COUNT];
    float weapon_debris_size[Q2PX_CW_COUNT];
    bool  weapon_vaporize[Q2PX_CW_COUNT];

    /* Network / prediction observation.  Read-only consumer values. */
    int   effective_rtt_ms;      /* NG effective_current_ms, else cls.measure.ping, else 0 */
    int   jitter_presentation_ms;
    bool  prediction_gate_open;  /* Ghost_WeaponPredictGateOpen()            */
    uint32_t connection_generation;

    /* Local-player display choice (cl_own_blood != 0), published by the
     * Adapter.  When false an event positively attributed to the LOCAL player
     * is suppressed entirely: no enhanced contact, no stock replay.  When true
     * such events are coalesced to at most ONE stock replay per transaction
     * (PO dispatch 2026-08-28 D). */
    bool  own_blood_allowed;
} q2px_contact_config_t;

/* Demo is an independent viewing mode, not a local multiplayer/SP session.
 * The MP "all players" switch includes the current player as well. */
static inline bool q2px_contact_source_allowed(const q2px_contact_config_t *cfg,
                                               bool local)
{
    if (cfg->mode == Q2PX_CONTACT_DEMO)
        return cfg->source_demos;
    if (cfg->mode == Q2PX_CONTACT_LIVE_MP && cfg->source_multiplayer)
        return true;
    return local ? cfg->source_player
                 : cfg->mode == Q2PX_CONTACT_LIVE_SP && cfg->source_monsters;
}

/* ------------------------------------------------------------------ */
/* Decisions returned to the Adapter.                                  */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_CONTACT_PASS_STOCK = 0,
    Q2PX_CONTACT_REPLACE_STOCK,
    Q2PX_CONTACT_AUGMENT_STOCK,
    /* Nothing is emitted for this event: neither an enhanced contact nor the
     * stock replay.  Distinct from PASS_STOCK on purpose - a pass-through
     * REPLAYS the original stock visual, a suppression does not.  The reason
     * says why (PO dispatch 2026-08-28 D). */
    Q2PX_CONTACT_SUPPRESS_ALL,
    /* The actor's material policy vetoed EVERY blood channel (MECHANICAL):
     * no enhanced blood, no stock replay, no wound, stain, reservoir or
     * corpse release - TE_MOREBLOOD included.  The only thing the Adapter may
     * present is the bounded non-blood response flagged by
     * `mechanical_response`, and only once per ledger record
     * (PO dispatch 2026-08-28 E). */
    Q2PX_CONTACT_VETO_BLOOD
} q2px_contact_policy_t;

typedef enum {
    Q2PX_CONTACT_SUPPRESS_NONE = 0,         /* policy != SUPPRESS_ALL       */
    /* The local player's own hit while own blood is hidden (cl_own_blood 0). */
    Q2PX_CONTACT_SUPPRESS_OWN_HIT_HIDDEN,
    /* The local player's own hit, own blood displayed, but this transaction
     * already carries its ONE bounded stock replay (multi-pellet delivery). */
    Q2PX_CONTACT_SUPPRESS_OWN_HIT_COALESCED
} q2px_contact_suppress_reason_t;

typedef struct {
    uint32_t              ordinal;      /* queue order within the message   */
    q2px_contact_policy_t policy;
    q2px_contact_suppress_reason_t suppress_reason; /* SUPPRESS_ALL only  */
    /* True for every event positively attributed to the LOCAL player (the
     * queued flag or the accepted own-hit classifier), whatever the policy. */
    bool                  own_hit;

    /* Meaningful only when policy != PASS_STOCK. */
    q2px_contact_weapon_t weapon;
    float                 confidence;
    float                 pos[3];
    float                 dir[3];
    bool                  have_actor;
    int                   actor_entity;
    uint32_t              actor_generation;
    float                 damage_proxy;   /* 1..200 scale                   */
    float                 sustained;      /* 0..1 sustained-fire factor     */
    bool                  vaporize;       /* additional visual family       */
    bool                  gib_evidence;   /* TE_MOREBLOOD correlated        */
    uint32_t              seed;
    uint32_t              record_id;      /* ledger slot, 0 = none          */
    /* False when this decision confirmed an existing provisional record in
     * place: the Adapter must upgrade the visuals it already owns and must NOT
     * spawn a second persistent contact (TZ 5.5.2 exactly-once). */
    bool                  record_is_new;
    /* True when the provisional visual must be smoothly re-anchored to `pos`
     * instead of being replaced (<= 24 wu, same receiver/model). */
    bool                  reanchor;
    /* The resolved material policy of the bound actor (UNKNOWN fallback when
     * there is no actor).  Every presentation path reads THIS, never a model
     * name: blood/wound/stain coefficients and permissions for REPLACE_STOCK,
     * and for VETO_BLOOD the class that vetoed. */
    q2px_contact_material_policy_t material;
    /* VETO_BLOOD only: this decision is the ONE bounded metal spark/debris
     * response of a MECHANICAL hit.  False on a duplicate confirmation of the
     * same ledger record, so the response fires exactly once. */
    bool                  mechanical_response;
} q2px_contact_decision_t;

/* One committed corpse release the Adapter must present (TZ 6.4). */
typedef struct {
    int      actor_entity;
    uint32_t actor_generation;
    float    origin[3];
    float    reservoir;       /* accumulated corpse blood mass */
    uint32_t seed;
    q2px_contact_weapon_t weapon;   /* strongest contributing profile */
    bool     vaporize;              /* add corpse residue + smoke     */
    /* The target's material policy.  The core never releases a target whose
     * policy forbids it; the Adapter re-checks `material.release` at the
     * presentation call site (defence in depth, Hard Rule #51). */
    q2px_contact_material_policy_t material;
} q2px_contact_corpse_release_t;

/* ------------------------------------------------------------------ */
/* Ledger record states.                                               */
/* ------------------------------------------------------------------ */

typedef enum {
    Q2PX_CONTACT_RECORD_FREE = 0,
    Q2PX_CONTACT_RECORD_PROVISIONAL,
    Q2PX_CONTACT_RECORD_COMMITTED,
    Q2PX_CONTACT_RECORD_FADING
} q2px_contact_record_state_t;

typedef struct {
    q2px_contact_record_state_t state;
    q2px_predicted_contact_key_t key;
    bool     have_key;
    uint32_t id;                     /* stable non-zero ledger id           */
    uint32_t admit_ms;
    uint32_t deadline_ms;            /* absolute expiry for a provisional   */
    uint32_t fade_end_ms;
    float    pos[3];
    float    dir[3];
    bool     flesh;
    bool     have_actor;
    int      actor_entity;
    uint32_t actor_generation;
    uint32_t seed;
    q2px_contact_weapon_t weapon;
    /* Exactly-once accounting: the SAME record is upgraded in place, so the
     * budget/damage charge is applied once and only once. */
    bool     charged;
    float    damage_proxy;
    bool     reanchor_active;
    uint32_t reanchor_end_ms;
    float    reanchor_from[3];
} q2px_contact_record_t;

/* ------------------------------------------------------------------ */
/* Per-target state.                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    bool     used;
    int      entity_number;
    uint32_t generation;
    uint32_t model_id;
    uint32_t first_ms;
    uint32_t last_contact_ms;
    uint32_t burst_start_ms;
    float    burst_damage;
    float    sustained;              /* 0..1 decaying accumulator           */
    uint32_t sustained_ms;
    float    reservoir;              /* corpse blood mass, confirmed only   */
    int      wound_count;
    q2px_contact_weapon_t last_weapon;
    q2px_contact_weapon_t strongest_weapon;
    float    strongest_corpse_coeff;
    bool     death_proven;
    bool     released;
    bool     vaporized;                  /* release vapor in addition to any
                                          * independently accumulated blood */
    float    last_origin[3];
    /* Death evidence, strongest first (TZ 6.4). */
    bool     ev_gib;
    bool     ev_death_frames;
    bool     ev_lethal_disappearance;
    bool     was_in_pvs;
    /* Material policy latched from the actor that created this target.  A
     * model-identity change invalidates the target, so it never drifts. */
    q2px_contact_material_policy_t material;
} q2px_contact_target_t;

/* ------------------------------------------------------------------ */
/* Diagnostic counters (zero-cost while diagnostics are off).          */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t messages;
    uint32_t queued;
    uint32_t queue_overflow;
    uint32_t resolved_pass;
    uint32_t resolved_replace;
    uint32_t resolved_augment;
    uint32_t resolved_suppress;     /* SUPPRESS_ALL decisions (any reason)  */
    uint32_t own_blood_rejected;    /* own-attributed events refused an
                                     * ENHANCED contact (every one of them)  */
    uint32_t own_hit_suppressed;    /* ... and hidden: cl_own_blood 0        */
    uint32_t own_hit_coalesced;     /* ... folded into the one replay        */
    uint32_t own_hit_replayed;      /* ... the one bounded stock replay      */
    uint32_t provisional_admitted;
    uint32_t provisional_committed;
    uint32_t provisional_rejected;
    uint32_t provisional_expired;
    uint32_t provisional_reanchored;
    uint32_t server_only_committed;
    uint32_t duplicate_commit_blocked;
    uint32_t records_evicted;
    uint32_t targets_evicted;
    uint32_t corpse_released;
    uint32_t corpse_denied_no_death;
    uint32_t identity_rejected;
    uint32_t transaction_clamped;   /* accepted contacts refused by the
                                     * per-message quality clamp (TZ 5.4)  */
    /* Material policy (dispatch 2026-08-28 E). */
    uint32_t material_blood_vetoed;     /* VETO_BLOOD decisions (MECHANICAL) */
    uint32_t material_gib_vetoed;       /* ... of which TE_MOREBLOOD events  */
    uint32_t material_reservoir_denied; /* confirmed contacts whose policy
                                         * forbids a corpse reservoir        */
    uint32_t material_release_denied;   /* proven deaths whose policy forbids
                                         * a corpse release                  */
} q2px_contact_stats_t;

/* ------------------------------------------------------------------ */
/* The core object.                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    q2px_contact_te_t te;
    uint32_t          ordinal;
} q2px_contact_pending_t;

/* The own-blood classifier.  The core NEVER implements a second one: this is
 * always the accepted own-hit filter, installed by the client Adapter.  A
 * static call-site guard proves the production install passes the real
 * classifier (Hard Rule #51: an injected seam proves the algorithm, never the
 * call). */
typedef bool (*q2px_contact_own_blood_fn)(const float pos[3], void *user);

typedef struct {
    q2px_contact_config_t cfg;
    bool                  cfg_valid;

    q2px_contact_own_blood_fn own_blood_fn;
    void                     *own_blood_user;

    /* transaction */
    bool     msg_open;
    uint32_t msg_now_ms;
    uint32_t msg_ordinal;
    q2px_contact_pending_t pending[Q2PX_CONTACT_QUEUE_MAX];
    uint32_t pending_count;
    bool     damage_dealt_seen;
    int      damage_dealt_amount;

    /* Adapter-supplied evidence for the CURRENT message. */
    q2px_contact_actor_t actors[Q2PX_CONTACT_ACTOR_MAX];
    uint32_t actor_count;

    /* results of the last end_message() */
    q2px_contact_decision_t decisions[Q2PX_CONTACT_DECISION_MAX];
    uint32_t decision_count;

    /* corpse releases produced by the last tick/end_message */
    q2px_contact_corpse_release_t releases[Q2PX_CONTACT_TARGET_MAX];
    uint32_t release_count;

    q2px_contact_record_t records[Q2PX_CONTACT_RECORD_MAX];
    uint32_t next_record_id;

    q2px_contact_target_t targets[Q2PX_CONTACT_TARGET_MAX];

    uint32_t connection_generation;
    uint32_t event_ordinal;          /* monotone seed input                 */
    uint32_t now_ms;

    q2px_contact_stats_t stats;
} q2px_contact_core_t;

/* ------------------------------------------------------------------ */
/* Interface.                                                          */
/* ------------------------------------------------------------------ */

void q2px_contact_core_reset(q2px_contact_core_t *core,
                             q2px_contact_reset_reason_t reason);

/* Publish this frame's resolved configuration.  Must be called before any
 * other entry point in a frame; a core with no config does zero work. */
void q2px_contact_core_configure(q2px_contact_core_t *core,
                                 const q2px_contact_config_t *cfg);

/* Install the accepted own-hit classifier.  Survives a reset. */
void q2px_contact_core_set_own_blood_fn(q2px_contact_core_t *core,
                                        q2px_contact_own_blood_fn fn,
                                        void *user);

/* True only when the master AND the layer master are on.  Every other entry
 * point returns immediately when this is false (TZ 2, zero-work contract). */
bool q2px_contact_core_enabled(const q2px_contact_core_t *core);

/* ---- transaction ---- */

void q2px_contact_core_begin_message(q2px_contact_core_t *core, uint32_t now_ms);

/* Supply the visible actor candidates from the received snapshot. */
void q2px_contact_core_set_actors(q2px_contact_core_t *core,
                                  const q2px_contact_actor_t *actors,
                                  uint32_t count);

/* Queue one candidate flesh temp entity.  Returns false when the queue is
 * full (stock effect is preserved for the excess) or the core is disabled. */
/* How many candidates are queued in the OPEN message, and the position of one
 * of them.  The Adapter uses these to re-sample its engine-side evidence at
 * end of message; the core still owns every decision. */
uint32_t q2px_contact_core_pending_count(const q2px_contact_core_t *core);
const float *q2px_contact_core_pending_pos(const q2px_contact_core_t *core,
                                           uint32_t index);
/* Replace the accepted-resolver evidence of one queued candidate.  Legal only
 * while the message is open; it changes evidence, never a decision. */
void q2px_contact_core_set_pending_local(q2px_contact_core_t *core,
                                         uint32_t index,
                                         const q2px_contact_local_source_t *src);
void q2px_contact_core_set_server_weapon(q2px_contact_core_t *core,
                                         uint32_t index,
                                         q2px_contact_weapon_t weapon);

bool q2px_contact_core_queue_te(q2px_contact_core_t *core,
                                const q2px_contact_te_t *te);

/* Same-message damage corroboration. */
void q2px_contact_core_note_damage_dealt(q2px_contact_core_t *core, int amount);

/* Resolve the whole transaction.  Deterministic: the same set of queued events
 * resolves identically regardless of the order they were queued in. */
void q2px_contact_core_end_message(q2px_contact_core_t *core);

uint32_t q2px_contact_core_decision_count(const q2px_contact_core_t *core);
const q2px_contact_decision_t *
q2px_contact_core_decision(const q2px_contact_core_t *core, uint32_t index);

/* ---- prediction ---- */

/* Admit one provisional predicted contact.  Returns the ledger id, or 0 when
 * refused (gate closed, disabled, duplicate key, no capacity). */
uint32_t q2px_contact_core_note_predicted(q2px_contact_core_t *core,
                                          const q2px_predicted_contact_t *event,
                                          uint32_t now_ms);

/* Apply one typed reconciliation result from the Ghost matcher.  Returns the
 * ledger id that was affected, or 0. */
uint32_t q2px_contact_core_note_resolution(
    q2px_contact_core_t *core,
    const q2px_predicted_contact_key_t *key,
    q2px_prediction_resolution_t resolution,
    const q2px_contact_confirmation_t *confirmation,
    uint32_t now_ms);

/* Reconciliation deadline for a record admitted now (TZ 5.5.3). */
int q2px_contact_core_deadline_ms(const q2px_contact_core_t *core);

/* ---- lifecycle ---- */

/* Advance expiry, fade, re-anchor and corpse release.  Pure: no clock read. */
void q2px_contact_core_tick(q2px_contact_core_t *core, uint32_t now_ms);

/* Actor observation used for death evidence and identity invalidation. */
void q2px_contact_core_observe_actors(q2px_contact_core_t *core,
                                      const q2px_contact_actor_t *actors,
                                      uint32_t count, uint32_t now_ms);

/* An entity slot was reset/reused or changed model identity: every record and
 * target bound to the OLD identity is invalidated (TZ 4.3, 11.2). */
void q2px_contact_core_invalidate_entity(q2px_contact_core_t *core,
                                         int entity_number,
                                         uint32_t old_generation);

uint32_t q2px_contact_core_release_count(const q2px_contact_core_t *core);
const q2px_contact_corpse_release_t *
q2px_contact_core_release(const q2px_contact_core_t *core, uint32_t index);

/* ---- introspection (diagnostics and tests) ---- */

const q2px_contact_stats_t *
q2px_contact_core_stats(const q2px_contact_core_t *core);

uint32_t q2px_contact_core_record_count(const q2px_contact_core_t *core,
                                        q2px_contact_record_state_t state);
const q2px_contact_record_t *
q2px_contact_core_find_record(const q2px_contact_core_t *core, uint32_t id);
const q2px_contact_target_t *
q2px_contact_core_find_target(const q2px_contact_core_t *core,
                              int entity_number, uint32_t generation);

/* Deterministic seed derivation.  Never uses a wall clock (TZ 11.2). */
uint32_t q2px_contact_core_seed(uint32_t frame, uint32_t ordinal,
                                int entity_number, uint32_t generation,
                                q2px_contact_weapon_t weapon);

/* The material policy the core actually applies for one supplied policy:
 * MECHANICAL is forced to zero blood and no wounds/stains/reservoir/release
 * whatever the caller wrote, NULL or an unclassified policy is the UNKNOWN
 * fallback (transient response only, never a corpse reservoir or release).
 * Exposed so tests prove the hard veto on the exact production function. */
q2px_contact_material_policy_t
q2px_contact_material_effective(const q2px_contact_material_policy_t *policy);

#endif /* Q2PROX_AVFX_CONTACT_CORE_H */
