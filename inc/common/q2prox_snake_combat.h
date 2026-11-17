/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_snake_combat.h — the ONE shared vocabulary of local-SP Snake combat.
 *
 * Three otherwise unrelated modules meet here and nowhere else:
 *
 *   src/refresh/avfx_surface_snakes.c        the only owner of a Visual Snake
 *   src/client/q2prox_sp_snake_combat_bridge.c   the local-SP gate and codec
 *   src/game/q2prox_sp_snake_combat.c        the only owner of gameplay truth
 *
 * Everything declared below is either a bounded wire record or a PURE policy
 * function implemented in `src/common/q2prox_snake_combat_policy.c`, which is
 * compiled into BOTH the engine and the Q2PRO-X game DLL and therefore may not
 * include a single engine header.  That is deliberate: an Encounter roll, a
 * cadence decision and a pose decode must give bit-identical answers on both
 * sides of the bridge, and the only way to guarantee that is one compiled
 * implementation with no ambient state.
 *
 * Vocabulary (memory/CONTEXT.md "AVFX Snake Combat Language" is authoritative):
 *   Visual Snake        renderer-owned creature; never owns health
 *   Engaged Snake       a Visual Snake temporarily admitted to the combat set
 *   Combat Pose         the compact bridge description of ONE Engaged Snake
 *   Service Epoch       one atomic refresh of EVERY admitted Combat Pose
 *   Snake Combat Proxy  the non-visual game-DLL trace/damage target
 *   Snake Damage Authority  the level-lifetime T_Damage attacker
 *   Encounter           one eligibility epoch of a Snake-target pair
 *   Authorized Monster Hit  the only thing allowed to reduce Snake HP
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* ------------------------------------------------------------------------- *
 * Bounds.  Storage capacity is NOT a runtime budget: `max_engaged` is the
 * user-visible budget (default 16) and Q2PX_SNAKE_COMBAT_MAX is the hard cap
 * that sizes every array on both sides.
 * ------------------------------------------------------------------------- */
#define Q2PX_SNAKE_COMBAT_DEFAULT_ENGAGED   16
#define Q2PX_SNAKE_COMBAT_MAX               32

/* One Service Epoch is at most eight ordered chunks of at most four Combat
 * Poses.  Both numbers are part of the wire contract: a decoder that accepts a
 * fifth record in a chunk, or a ninth chunk, is rejected. */
#define Q2PX_SNAKE_EPOCH_CHUNK_POSES        4
#define Q2PX_SNAKE_EPOCH_MAX_CHUNKS         8

/* Service cadence and the freshness latch. */
#define Q2PX_SNAKE_EPOCH_INTERVAL_MS        100     /* exactly 10 Hz */
#define Q2PX_SNAKE_POSE_STALE_MS            350     /* fail-closed after this */

/* Wire protocol version.  A pose command carrying anything else is discarded
 * without touching a single byte of game state. */
/* Bumped to 2 when the pose grew the body half-length: a mismatched pair now
 * fails closed instead of misreading a record. */
#define Q2PX_SNAKE_WIRE_VERSION             2

/* Encoded record size: 18 packed bytes -> exactly 24 base64url characters, so
 * a full four-pose chunk payload is 96 characters and a complete command stays
 * far inside MAX_STRING_CHARS (proved by the codec fixture, not by argument). */
/* 21, not 19: the wire encoder packs three bytes into four characters and
 * refuses anything that is not a multiple of three, so the record is padded
 * to the next multiple and bytes 19..20 are reserved zero. */
#define Q2PX_SNAKE_POSE_BYTES               21
#define Q2PX_SNAKE_POSE_CHARS               28
#define Q2PX_SNAKE_CHUNK_BYTES              (Q2PX_SNAKE_POSE_BYTES * Q2PX_SNAKE_EPOCH_CHUNK_POSES)
#define Q2PX_SNAKE_CHUNK_CHARS              (Q2PX_SNAKE_POSE_CHARS * Q2PX_SNAKE_EPOCH_CHUNK_POSES)

/* Quantisation.  Anchor is half-world-unit fixed point in int16, which covers
 * +-16383 wu — four times the Quake II world extent — and is two orders of
 * magnitude finer than the smallest legal bite reach (8 wu). */
#define Q2PX_SNAKE_ANCHOR_SCALE             2.0f
#define Q2PX_SNAKE_RADIUS_SCALE             4.0f
/* Body half-length in quarters of a world unit: 0..1020 wu covers every Snake
 * the renderer builds, and one byte is all a reach test needs. */
#define Q2PX_SNAKE_HALFLEN_SCALE            0.25f
#define Q2PX_SNAKE_SPEED_SCALE              4.0f

/* Route-state bits carried by a Combat Pose.  They describe what the RENDERER
 * knows about its own creature; none of them is gameplay authority. */
enum {
    Q2PX_SNAKE_ROUTE_ALIVE      = 1u << 0,
    Q2PX_SNAKE_ROUTE_MOVING     = 1u << 1,
    Q2PX_SNAKE_ROUTE_RAISED     = 1u << 2,   /* head lifted / watching */
    Q2PX_SNAKE_ROUTE_FEEDING    = 1u << 3,   /* busy on analytic prey */
    Q2PX_SNAKE_ROUTE_TRUE3D     = 1u << 4,
    Q2PX_SNAKE_ROUTE_ENGAGED    = 1u << 5,   /* renderer already steers to a target */
};

/* ------------------------------------------------------------------------- *
 * Combat Pose — the ONLY thing that crosses the client/game seam per Snake.
 * It is deliberately not the renderer's eight-point body: the game DLL needs a
 * targetable anchor, a conservative hull and motion, and nothing else.
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t identity;      /* stable Visual Snake identity */
    float    anchor[3];     /* targetable head / forward-body world point */
    float    normal[3];     /* support normal under the anchor */
    float    forward[3];    /* unit travel direction (z always 0) */
    float    speed;         /* world units per second */
    float    extent;        /* conservative compact hull half-extent, wu */
    float    radius;        /* body radius, wu */
    /* Half the body length.  The strike ANIMATION extends body_length * 0.48
     * from the head, so without this the damage gate sat far below what the
     * visible lunge already reached and a monster standing on the body of a
     * long Snake was never bitten. */
    float    half_length;
    uint32_t route_state;   /* Q2PX_SNAKE_ROUTE_* */
} q2px_snake_pose_t;

/* Pack/unpack one pose.  `out` must have room for Q2PX_SNAKE_POSE_BYTES.
 * Packing clamps; unpacking never produces a non-finite value.  Returns false
 * only on a NULL argument, so a caller can never be handed half a record. */
bool Q2PX_SnakePose_Pack(const q2px_snake_pose_t *in, uint8_t *out);
bool Q2PX_SnakePose_Unpack(const uint8_t *in, q2px_snake_pose_t *out);

/* base64url (A-Z a-z 0-9 - _), no padding.  The alphabet deliberately excludes
 * every byte the console tokenizer treats specially: whitespace, quote,
 * semicolon, backslash, slash (comment) and dollar (macro expansion).  A seam
 * that is blind to its call site is exactly how the mod-config transaction
 * failed (Hard Rule #51), so the alphabet is part of this contract and is
 * asserted statically.
 *
 * Encode writes `n_bytes * 4 / 3` characters plus a NUL and returns the
 * character count, or 0 on any bounds failure.  Decode validates the ENTIRE
 * string before writing a single output byte and returns the byte count, or 0
 * on any illegal character or length. */
int  Q2PX_SnakeWire_Encode(const uint8_t *bytes, int n_bytes,
                           char *out, int out_size);
int  Q2PX_SnakeWire_Decode(const char *text, uint8_t *out, int out_size);

/* ------------------------------------------------------------------------- *
 * Encounter probability.  One deterministic decision per Snake-target pair
 * epoch — never per frame, per bite or per server tick, so a rejected pair can
 * never creep toward 100% and the answer cannot move with FPS.
 * ------------------------------------------------------------------------- */
typedef enum {
    Q2PX_SNAKE_DIR_SNAKE_TO_MONSTER = 0,
    Q2PX_SNAKE_DIR_SNAKE_TO_PLAYER,
    Q2PX_SNAKE_DIR_MONSTER_TO_SNAKE,
} q2px_snake_direction_t;

/* `chance` is 0..100.  0 rejects every Encounter and 100 accepts every one,
 * exactly; in between the distribution over distinct pairs is uniform. */
bool Q2PX_SnakePolicy_AcceptEncounter(uint32_t map_generation,
                                      uint32_t snake_identity,
                                      uint32_t target_entnum,
                                      uint32_t target_spawn_serial,
                                      uint32_t encounter_ordinal,
                                      q2px_snake_direction_t direction,
                                      int chance);

/* ------------------------------------------------------------------------- *
 * Authoritative clamps.  The client registers the cvars and the game DLL
 * re-clamps through these same functions, so a bridge command can never widen
 * a menu limit (the binding lesson of the AVFX lightning bridge).
 * ------------------------------------------------------------------------- */
int   Q2PX_SnakePolicy_ClampHealth(int value);       /* 1..1000 */
int   Q2PX_SnakePolicy_ClampEngaged(int value);      /* 1..32   */
int   Q2PX_SnakePolicy_ClampDamage(int value);       /* 1..1000 */
int   Q2PX_SnakePolicy_ClampChance(int value);       /* 0..100  */
float Q2PX_SnakePolicy_ClampZone(float value);
/* Skill ladder for the SURVIVABILITY and FORCE controls only: Snake HP, the
 * damage a Snake deals, and the damage monsters deal to Snakes.  The configured
 * number is the skill-0 value; see the definition for why the ladder is
 * 1/2/3/4 and what stock does. */
float Q2PX_SnakePolicy_SkillScale(float skill);
int   Q2PX_SnakePolicy_ScaleDamage(int configured, float skill);
int   Q2PX_SnakePolicy_ScaleHealth(int configured, float skill);       /* 32..2048 wu */
float Q2PX_SnakePolicy_ClampReach(float value);      /* 8..128 wu */
float Q2PX_SnakePolicy_ClampInterval(float value);   /* 0.10..10.00 s */

/* Bite reach scales with the visible Snake, but only upward and only inside
 * the user's clamp: a huge Snake must be able to reach, a tiny one must not
 * grow a free reach bonus. */
float Q2PX_SnakePolicy_EffectiveReach(float configured_reach,
                                      float body_radius_wu,
                                      float body_half_length_wu);

/* A pose is authoritative only inside the freshness window.  `now_ms` and
 * `stamp_ms` are unsigned millisecond clocks; the subtraction is wrap-safe. */
bool Q2PX_SnakePolicy_PoseFresh(uint32_t now_ms, uint32_t stamp_ms);

/* Deterministic farthest-first retirement order when `max_engaged` shrinks.
 * Returns the index into `distance2` that must be retired next, or -1 when
 * `count` already fits.  Engaged entries are never reordered by anything else,
 * so a newly visible Snake can never evict a nearer active encounter. */
int Q2PX_SnakePolicy_RetireIndex(const float *distance2, int count, int budget);

/* ------------------------------------------------------------------------- *
 * Outcomes — game DLL to client, over the private in-process channel.
 * Every record is keyed by {generation, sequence, identity} and is idempotent:
 * a duplicate or reordered record can never apply a second steering change,
 * strike, blood film or carcass.
 * ------------------------------------------------------------------------- */
typedef enum {
    Q2PX_SNAKE_OUTCOME_TARGET = 0,   /* steer this Snake toward data point */
    Q2PX_SNAKE_OUTCOME_RELEASE,      /* stop steering; encounter ended */
    Q2PX_SNAKE_OUTCOME_BITE,         /* an accepted bite landed at `point` */
    Q2PX_SNAKE_OUTCOME_HIT,          /* this Snake lost HP */
    Q2PX_SNAKE_OUTCOME_DEATH,        /* this Snake's HP reached zero */
} q2px_snake_outcome_kind_t;

#define Q2PX_SNAKE_OUTCOME_MAGIC    0x534e4b31u   /* 'SNK1' */

typedef struct q2px_snake_outcome_s {
    uint32_t magic;          /* Q2PX_SNAKE_OUTCOME_MAGIC */
    uint32_t kind;           /* q2px_snake_outcome_kind_t */
    uint32_t generation;     /* combat session generation */
    uint32_t sequence;       /* monotonic per session */
    uint32_t identity;       /* exact Visual Snake identity */
    uint32_t target_entnum;  /* 0 when not applicable */
    uint32_t target_serial;  /* game-owned spawn serial of the target */
    int32_t  amount;         /* applied damage / remaining HP, kind-specific */
    float    point[3];       /* world point of the outcome (head anchor) */
} q2px_snake_outcome_t;

/* The private engine extension the game DLL obtains through
 * game_import_ex_t::GetExtension.  It is NOT a console command: it cannot be
 * invoked from a demo, a network stufftext or a remote server, and it is
 * unaffected by cl_ignore_stufftext. */
#define Q2PX_SNAKE_COMBAT_API_V2    "Q2PX_SNAKE_COMBAT_API_V2"

/* How many interest points the authoritative side may publish per tick.  They
 * exist so the renderer's candidate subset can include the Snakes that are near
 * MONSTERS and not only the ones near the player - without the renderer or the
 * client having to know what a monster is. */
#define Q2PX_SNAKE_INTEREST_MAX     16

typedef struct {
    /* Declare/withdraw the local-SP combat session.  The ENGINE re-validates
     * loopback + single client + non-dedicated before latching, so a foreign
     * game DLL that happens to set our private SVF bits can never make an
     * ordinary trace skip its entities. */
    bool (*set_session)(bool active);
    /* Deliver one bounded outcome record to the local client of this loopback
     * session.  Returns false when there is no eligible local client. */
    bool (*outcome)(const void *record, unsigned size);
    /* A monotonic microsecond clock.  The game DLL has no timer of its own, and
     * the alternative to this is inferring the authoritative side's cost from
     * whole-frame time, which needs a foreground fps leg to mean anything.  Two
     * calls per server frame at 10 Hz is a constant 20 calls a second. */
    unsigned (*micros)(void);
    /* Publish this tick's interest points (nearby monster centres, nearest
     * first, at most Q2PX_SNAKE_INTEREST_MAX).  Purely a candidate-selection
     * hint: it cannot damage anything, cannot steer a Snake and is dropped
     * entirely when the master is off.  Passing count 0 clears it. */
    void (*interest)(const float (*points)[3], int count);
} q2px_snake_combat_api_v1_t;
