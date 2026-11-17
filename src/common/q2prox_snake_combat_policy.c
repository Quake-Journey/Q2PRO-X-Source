/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Pure local-SP Snake combat policy and wire codec.
 *
 * This translation unit is compiled into BOTH `Q2PRO-X.exe` and
 * `baseq2/q2pro-x/gamex86_64.dll` and therefore includes NO engine header, no
 * cvar, no clock and no allocator.  Everything here is a function of its
 * arguments alone.  That is the whole point: an Encounter decision, a cadence
 * clamp and a pose decode must give bit-identical answers on the renderer side
 * and on the authoritative side, and a second hand-written copy of any of them
 * would drift the first time one side was edited.
 */

#include "common/q2prox_snake_combat.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* helpers                                                             */

static float sc_clampf_(float v, float lo, float hi)
{
    if (!(v == v))                      /* NaN */
        return lo;
    if (v == INFINITY)
        return hi;
    if (v == -INFINITY)
        return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

static int sc_clampi_(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int16_t sc_pack_anchor_(float wu)
{
    float q = sc_clampf_(wu * Q2PX_SNAKE_ANCHOR_SCALE, -32767.0f, 32767.0f);
    return (int16_t)(q >= 0.0f ? (q + 0.5f) : (q - 0.5f));
}

static int8_t sc_pack_unit_(float v)
{
    float q = sc_clampf_(v, -1.0f, 1.0f) * 127.0f;
    return (int8_t)(q >= 0.0f ? (q + 0.5f) : (q - 0.5f));
}

static uint8_t sc_pack_u8_(float v, float scale)
{
    float q = sc_clampf_(v * scale, 0.0f, 255.0f);
    return (uint8_t)(q + 0.5f);
}

static void sc_put16_(uint8_t *p, int16_t v)
{
    uint16_t u = (uint16_t)v;
    p[0] = (uint8_t)(u & 0xffu);
    p[1] = (uint8_t)((u >> 8) & 0xffu);
}

static int16_t sc_get16_(const uint8_t *p)
{
    uint16_t u = (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
    return (int16_t)u;
}

static void sc_put32_(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t sc_get32_(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------ */
/* Combat Pose packing                                                 */
/*                                                                     */
/* Layout, exactly 18 bytes:                                           */
/*   0..3    identity            u32 LE                                */
/*   4..9    anchor xyz          3 x s16 LE, 1/2 world unit             */
/*   10..12  support normal xyz  3 x s8, /127                           */
/*   13      travel heading      u8, 0..255 -> 0..2pi                   */
/*   14      speed               u8, x4 wu/s (0..1020)                  */
/*   15      hull half-extent    u8, wu (0..255)                        */
/*   16      body radius         u8, x4 wu (0..63.75)                   */
/*   17      route state bits    u8                                     */
/* ------------------------------------------------------------------ */

bool Q2PX_SnakePose_Pack(const q2px_snake_pose_t *in, uint8_t *out)
{
    if (!in || !out)
        return false;

    sc_put32_(out + 0, in->identity);
    for (int i = 0; i < 3; i++)
        sc_put16_(out + 4 + i * 2, sc_pack_anchor_(in->anchor[i]));
    for (int i = 0; i < 3; i++)
        out[10 + i] = (uint8_t)sc_pack_unit_(in->normal[i]);

    /* Direction travels as one heading byte rather than a vector: the game DLL
     * only needs it to bias an approach and to reject an impossible
     * displacement, and two bytes of vector precision would buy nothing. */
    float heading = atan2f(sc_clampf_(in->forward[1], -1.0f, 1.0f),
                           sc_clampf_(in->forward[0], -1.0f, 1.0f));
    if (heading < 0.0f)
        heading += 2.0f * (float)M_PI;
    float turns = heading / (2.0f * (float)M_PI);
    int hb = (int)(sc_clampf_(turns, 0.0f, 0.99999f) * 256.0f);
    out[13] = (uint8_t)sc_clampi_(hb, 0, 255);

    out[14] = sc_pack_u8_(in->speed, 1.0f / Q2PX_SNAKE_SPEED_SCALE);
    out[15] = sc_pack_u8_(in->extent, 1.0f);
    out[16] = sc_pack_u8_(in->radius, Q2PX_SNAKE_RADIUS_SCALE);
    out[17] = (uint8_t)(in->route_state & 0xffu);
    out[18] = sc_pack_u8_(in->half_length, Q2PX_SNAKE_HALFLEN_SCALE);
    out[19] = 0;                 /* reserved: the wire encoder takes only */
    out[20] = 0;                 /* multiples of three bytes */
    return true;
}

bool Q2PX_SnakePose_Unpack(const uint8_t *in, q2px_snake_pose_t *out)
{
    if (!in || !out)
        return false;

    memset(out, 0, sizeof(*out));
    out->identity = sc_get32_(in + 0);
    for (int i = 0; i < 3; i++)
        out->anchor[i] = (float)sc_get16_(in + 4 + i * 2) / Q2PX_SNAKE_ANCHOR_SCALE;

    float nlen2 = 0.0f;
    for (int i = 0; i < 3; i++) {
        out->normal[i] = (float)(int8_t)in[10 + i] / 127.0f;
        nlen2 += out->normal[i] * out->normal[i];
    }
    if (nlen2 < 0.10f) {
        /* A degenerate support normal is replaced with world up rather than
         * propagated: every consumer builds a basis from it. */
        out->normal[0] = out->normal[1] = 0.0f;
        out->normal[2] = 1.0f;
    } else {
        float inv = 1.0f / sqrtf(nlen2);
        for (int i = 0; i < 3; i++)
            out->normal[i] *= inv;
    }

    float heading = ((float)in[13] / 256.0f) * 2.0f * (float)M_PI;
    out->forward[0] = cosf(heading);
    out->forward[1] = sinf(heading);
    out->forward[2] = 0.0f;

    out->speed  = (float)in[14] * Q2PX_SNAKE_SPEED_SCALE;
    out->extent = (float)in[15];
    out->radius = (float)in[16] / Q2PX_SNAKE_RADIUS_SCALE;
    out->route_state = in[17];
    out->half_length = (float)in[18] / Q2PX_SNAKE_HALFLEN_SCALE;
    return true;
}

/* ------------------------------------------------------------------ */
/* base64url transport                                                 */

/* The alphabet excludes every byte the console tokenizer treats specially:
 * space, tab, newline, '"', ';', '\\', '/' and '$'.  This is a call-site
 * property of the contract, not an implementation detail (Hard Rule #51). */
static const char sc_b64_[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static int sc_b64_value_(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

int Q2PX_SnakeWire_Encode(const uint8_t *bytes, int n_bytes,
                          char *out, int out_size)
{
    if (!bytes || !out || n_bytes <= 0 || (n_bytes % 3) != 0)
        return 0;
    int chars = n_bytes / 3 * 4;
    if (out_size < chars + 1)
        return 0;
    for (int i = 0, o = 0; i < n_bytes; i += 3, o += 4) {
        uint32_t v = ((uint32_t)bytes[i] << 16)
                   | ((uint32_t)bytes[i + 1] << 8)
                   | (uint32_t)bytes[i + 2];
        out[o + 0] = sc_b64_[(v >> 18) & 63u];
        out[o + 1] = sc_b64_[(v >> 12) & 63u];
        out[o + 2] = sc_b64_[(v >> 6) & 63u];
        out[o + 3] = sc_b64_[v & 63u];
    }
    out[chars] = 0;
    return chars;
}

int Q2PX_SnakeWire_Decode(const char *text, uint8_t *out, int out_size)
{
    if (!text || !out)
        return 0;

    /* Validate the COMPLETE string first.  A decoder that writes as it parses
     * leaves half a record behind on the first illegal character, and half a
     * record is exactly the partial state mutation the contract forbids. */
    int n = 0;
    while (text[n])
        n++;
    if (n <= 0 || (n % 4) != 0)
        return 0;
    int bytes = n / 4 * 3;
    if (bytes > out_size)
        return 0;
    for (int i = 0; i < n; i++) {
        if (sc_b64_value_(text[i]) < 0)
            return 0;
    }

    for (int i = 0, o = 0; i < n; i += 4, o += 3) {
        uint32_t v = ((uint32_t)sc_b64_value_(text[i]) << 18)
                   | ((uint32_t)sc_b64_value_(text[i + 1]) << 12)
                   | ((uint32_t)sc_b64_value_(text[i + 2]) << 6)
                   | (uint32_t)sc_b64_value_(text[i + 3]);
        out[o + 0] = (uint8_t)((v >> 16) & 0xffu);
        out[o + 1] = (uint8_t)((v >> 8) & 0xffu);
        out[o + 2] = (uint8_t)(v & 0xffu);
    }
    return bytes;
}

/* ------------------------------------------------------------------ */
/* Encounter probability                                               */

static uint32_t sc_mix_(uint32_t h, uint32_t v)
{
    h ^= v;
    h *= 0x9e3779b1u;
    h ^= h >> 15;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

bool Q2PX_SnakePolicy_AcceptEncounter(uint32_t map_generation,
                                     uint32_t snake_identity,
                                     uint32_t target_entnum,
                                     uint32_t target_spawn_serial,
                                     uint32_t encounter_ordinal,
                                     q2px_snake_direction_t direction,
                                     int chance)
{
    chance = Q2PX_SnakePolicy_ClampChance(chance);
    /* 0 and 100 are EXACT, not "almost never" / "almost always": a user who
     * sets 0 must never see a bite, and a user who sets 100 must never see a
     * pair silently rejected. */
    if (chance <= 0)
        return false;
    if (chance >= 100)
        return true;

    uint32_t h = 0x811c9dc5u;
    h = sc_mix_(h, map_generation);
    h = sc_mix_(h, snake_identity);
    h = sc_mix_(h, target_entnum);
    h = sc_mix_(h, target_spawn_serial);
    h = sc_mix_(h, encounter_ordinal);
    h = sc_mix_(h, (uint32_t)direction + 0x5bf03635u);
    /* Uniform over the pair space; no clock, no frame counter, no RNG state,
     * so render FPS and server FPS cannot move the answer. */
    return (int)(h % 100u) < chance;
}

/* ------------------------------------------------------------------ */
/* Authoritative clamps                                                */

int Q2PX_SnakePolicy_ClampHealth(int value)  { return sc_clampi_(value, 1, 1000); }
int Q2PX_SnakePolicy_ClampEngaged(int value) { return sc_clampi_(value, 1, Q2PX_SNAKE_COMBAT_MAX); }
int Q2PX_SnakePolicy_ClampDamage(int value)  { return sc_clampi_(value, 1, 1000); }
int Q2PX_SnakePolicy_ClampChance(int value)  { return sc_clampi_(value, 0, 100); }

float Q2PX_SnakePolicy_ClampZone(float value)     { return sc_clampf_(value, 32.0f, 2048.0f); }
float Q2PX_SnakePolicy_ClampReach(float value)    { return sc_clampf_(value, 8.0f, 128.0f); }
float Q2PX_SnakePolicy_ClampInterval(float value) { return sc_clampf_(value, 0.10f, 10.00f); }

/* The configured number is the SKILL-0 value and is multiplied from there.
 *
 * There is no single stock ladder to copy: stock halves what the PLAYER receives
 * at skill 0 and leaves skills 1..3 alone (g_combat.c), scales monster attack
 * CHANCE by 0.5/1/2/2 (g_ai.c M_CheckAttack), and does not scale monster HEALTH
 * by skill at all - skill only decides which monsters spawn (g_spawn.c).  This
 * ladder is monotone and sits inside those two: stock's damage step from skill 0
 * to 1 is x2, and stock's aggression reaches x4 by skill 2.
 *
 * PURE: no clock, no RNG, no cvar reads - the same reason the rest of this
 * module is compiled into both the engine and the game DLL. */
float Q2PX_SnakePolicy_SkillScale(float skill)
{
    int s = (int)sc_clampf_(skill, 0.0f, 3.0f);
    static const float ladder[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    return ladder[s];
}

int Q2PX_SnakePolicy_ScaleDamage(int configured, float skill)
{
    float scaled = (float)Q2PX_SnakePolicy_ClampDamage(configured)
                 * Q2PX_SnakePolicy_SkillScale(skill);
    int out = (int)(scaled + 0.5f);
    return out < 1 ? 1 : (out > 400 ? 400 : out);
}

int Q2PX_SnakePolicy_ScaleHealth(int configured, float skill)
{
    float scaled = (float)Q2PX_SnakePolicy_ClampHealth(configured)
                 * Q2PX_SnakePolicy_SkillScale(skill);
    int out = (int)(scaled + 0.5f);
    return out < 1 ? 1 : (out > 4000 ? 4000 : out);
}


float Q2PX_SnakePolicy_EffectiveReach(float configured_reach, float body_radius_wu,
                                      float body_half_length_wu)
{
    float reach = Q2PX_SnakePolicy_ClampReach(configured_reach);
    float radius = sc_clampf_(body_radius_wu, 0.0f, 512.0f);
    /* A Snake scaled up by the public Size control has a physically longer
     * head; the reach follows it, but only upward. */
    float scaled = reach + radius * 1.5f;
    if (scaled < reach)
        scaled = reach;
    /* The RADIUS bonus still never lifts the reach past the user's own upper
     * clamp - that property is what makes the slider mean what it says.  Only
     * the body lunge below may go further, and only as far as it visibly does. */
    scaled = sc_clampf_(scaled, 8.0f, 128.0f);
    /* And a long animal can turn and strike anything alongside it.  The
     * renderer's own lunge already extends body_length * 0.48 from the head
     * (`snake_feed_head_`), so anything the ANIMATION visibly reaches must be
     * biteable: with the gate capped below that, a monster standing on the body
     * of a long Snake was never bitten no matter how close it stood - measured
     * on his test2 route as a median head-to-monster distance of 199 wu against
     * a 128 wu gate. */
    float half = sc_clampf_(body_half_length_wu, 0.0f, 1024.0f);
    float lunge = half * 2.0f * 0.48f;
    if (lunge > scaled)
        scaled = lunge;
    return sc_clampf_(scaled, 8.0f, 1024.0f);
}

bool Q2PX_SnakePolicy_PoseFresh(uint32_t now_ms, uint32_t stamp_ms)
{
    uint32_t age = now_ms - stamp_ms;      /* wrap-safe unsigned subtraction */
    return age <= (uint32_t)Q2PX_SNAKE_POSE_STALE_MS;
}

int Q2PX_SnakePolicy_RetireIndex(const float *distance2, int count, int budget)
{
    if (!distance2 || count <= 0)
        return -1;
    budget = Q2PX_SnakePolicy_ClampEngaged(budget);
    if (count <= budget)
        return -1;
    /* Farthest first, and on an exact tie the HIGHEST index, so the order is
     * total and reproducible instead of depending on iteration luck. */
    int worst = 0;
    for (int i = 1; i < count; i++) {
        if (distance2[i] >= distance2[worst])
            worst = i;
    }
    return worst;
}
