/*
 * Behavioural test for the PRODUCTION Q2PRO-X 1.6 Player Contact Effects core.
 *
 * Compiles src/client/avfx_contact_core.c directly (see
 * tools/check_avfx_contact_core.py), so a GREEN result is a statement about
 * shipped code, not about a model of it.
 *
 * Covers the TZ section 12.1 order: transaction ordering, confidence,
 * own-damage rejection, multiple blood events, multiple visible targets,
 * unattributed pass-through, independent blood and vaporization, sustained
 * accumulation, death
 * evidence, entity reuse, lifetime and deterministic eviction, plus
 * predicted-first / server-first / rejected / timeout / correction-mismatch
 * reconciliation at low and high effective RTT.
 *
 * Every case ASSERTS.  A case that only prints is not a test (Hard Rule #46).
 */

#include "avfx_contact_core.h"
#include "avfx_contact_material.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void check(int condition, const char *name)
{
    checks++;
    if (!condition) {
        failures++;
        printf("RED : %s\n", name);
    }
}

static void check_near(float got, float want, float tol, const char *name)
{
    checks++;
    if (!(fabsf(got - want) <= tol)) {
        failures++;
        printf("RED : %s (got %.4f want %.4f)\n", name, got, want);
    }
}

/* ------------------------------------------------------------------ */
/* Fixtures                                                            */
/* ------------------------------------------------------------------ */

static q2px_contact_config_t base_config(void)
{
    q2px_contact_config_t cfg;
    int i;

    memset(&cfg, 0, sizeof(cfg));
    cfg.master_avfx = true;
    cfg.layer = true;
    cfg.source_player = true;
    cfg.quality = 2;                 /* High -> accept budget 16 */
    cfg.lod = 1.0f;
    cfg.distance = 2048.0f;
    cfg.blood = true;
    cfg.blood_model = true;
    cfg.blood_spray = true;
    cfg.blood_surface = true;
    cfg.blood_corpse = true;
    cfg.blood_water = true;
    cfg.decals = true;
    cfg.vaporize = true;
    cfg.blood_amount = 1.0f;
    cfg.blood_sustained = 1.0f;
    cfg.corpse_flow = 1.0f;
    cfg.model_lifetime_ms = 45000;
    cfg.surface_lifetime_ms = 90000;
    cfg.corpse_lifetime_ms = 120000;
    cfg.decal_lifetime_ms = 120000;
    cfg.vapor_residue_lifetime_ms = 75000;
    cfg.vapor_smoke_lifetime_ms = 9000;
    cfg.max_targets = 32;
    cfg.max_model_marks = 96;
    cfg.max_surface_blood = 384;
    cfg.max_decals = 512;
    cfg.max_vapor = 128;
    cfg.max_droplets = 768;
    cfg.max_collision_probes = 192;
    for (i = 0; i < Q2PX_CW_COUNT; i++) {
        const q2px_contact_weapon_profile_t *p =
            q2px_contact_weapon_profile((q2px_contact_weapon_t)i);
        cfg.weapon_enable[i] = true;
        cfg.weapon_live_blood[i] = p->live_blood;
        cfg.weapon_corpse_blood[i] = p->corpse_blood;
        cfg.weapon_decal[i] = p->decal;
        cfg.weapon_vaporize[i] = p->vaporize;
    }
    cfg.effective_rtt_ms = 20;
    cfg.jitter_presentation_ms = 0;
    cfg.prediction_gate_open = true;
    cfg.connection_generation = 7;
    /* cl_own_blood's Factory default is 1; the own-hit cases below set both
     * values explicitly, this is only the base line. */
    cfg.own_blood_allowed = true;
    return cfg;
}

static void boot(q2px_contact_core_t *core, const q2px_contact_config_t *cfg)
{
    memset(core, 0, sizeof(*core));
    q2px_contact_core_reset(core, Q2PX_CONTACT_RESET_INIT);
    q2px_contact_core_configure(core, cfg);
}

static q2px_contact_actor_t actor_at(int entnum, uint32_t gen,
                                     float x, float y, float z)
{
    q2px_contact_actor_t a;
    memset(&a, 0, sizeof(a));
    a.entity_number = entnum;
    a.generation = gen;
    a.origin[0] = x; a.origin[1] = y; a.origin[2] = z;
    a.mins[0] = x - 16.0f; a.mins[1] = y - 16.0f; a.mins[2] = z - 24.0f;
    a.maxs[0] = x + 16.0f; a.maxs[1] = y + 16.0f; a.maxs[2] = z + 32.0f;
    a.alive = true;
    a.model_id = 0xA11A5u;
    a.base_player_model = true;
    a.frame = 1;
    /* A base player model is biological through the player identity path
     * (dispatch 2026-08-28 E); the fixture actor carries that policy so the
     * blood, reservoir and release contracts below keep their meaning. */
    a.material.cls = Q2PX_CONTACT_MATERIAL_ORGANIC;
    a.material.blood = 1.0f;
    a.material.debris = 0.0f;
    a.material.wounds = true;
    a.material.stains = true;
    a.material.reservoir = true;
    a.material.release = true;
    return a;
}

static q2px_contact_material_policy_t material_of(
    q2px_contact_material_class_t cls, float blood, float debris,
    bool wounds, bool stains, bool reservoir, bool release)
{
    q2px_contact_material_policy_t m;
    memset(&m, 0, sizeof(m));
    m.cls = cls;
    m.blood = blood;
    m.debris = debris;
    m.wounds = wounds;
    m.stains = stains;
    m.reservoir = reservoir;
    m.release = release;
    return m;
}

/* A TE with a full accepted-resolver match aimed straight at `pos`. */
static q2px_contact_te_t blood_te(q2px_contact_weapon_t weapon,
                                  float x, float y, float z)
{
    q2px_contact_te_t te;
    float len;

    memset(&te, 0, sizeof(te));
    te.kind = Q2PX_CONTACT_TE_BLOOD;
    te.pos[0] = x; te.pos[1] = y; te.pos[2] = z;
    te.dir[0] = 0.0f; te.dir[1] = 0.0f; te.dir[2] = 1.0f;
    te.local.resolver_match = true;
    te.local.weapon = weapon;
    te.local.have_start = true;
    te.local.start[0] = x - 200.0f;
    te.local.start[1] = y;
    te.local.start[2] = z;
    te.local.forward[0] = 1.0f;
    te.local.forward[1] = 0.0f;
    te.local.forward[2] = 0.0f;
    len = 200.0f;
    te.local.path_distance = len;
    te.local.age_ms = 30;
    return te;
}

static const q2px_contact_decision_t *
decision_for_ordinal(const q2px_contact_core_t *core, uint32_t ordinal)
{
    uint32_t i;
    for (i = 0; i < q2px_contact_core_decision_count(core); i++) {
        const q2px_contact_decision_t *d = q2px_contact_core_decision(core, i);
        if (d->ordinal == ordinal)
            return d;
    }
    return NULL;
}

static const q2px_contact_decision_t *
decision_near(const q2px_contact_core_t *core, float x)
{
    uint32_t i;
    for (i = 0; i < q2px_contact_core_decision_count(core); i++) {
        const q2px_contact_decision_t *d = q2px_contact_core_decision(core, i);
        if (fabsf(d->pos[0] - x) < 0.01f)
            return d;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 1. Zero-work contract                                               */
/* ------------------------------------------------------------------ */

static void test_zero_work(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_predicted_contact_t pred;

    cfg.master_avfx = false;
    boot(&core, &cfg);
    check(!q2px_contact_core_enabled(&core), "zero-work: cl_avfx 0 disables the layer");
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    check(!q2px_contact_core_queue_te(&core, &te), "zero-work: no queueing with master off");
    q2px_contact_core_note_damage_dealt(&core, 50);
    q2px_contact_core_end_message(&core);
    check(q2px_contact_core_decision_count(&core) == 0, "zero-work: no decisions with master off");
    q2px_contact_core_tick(&core, 1100);
    check(q2px_contact_core_stats(&core)->queued == 0, "zero-work: no queue counter with master off");
    check(q2px_contact_core_stats(&core)->messages == 0, "zero-work: no message counter with master off");

    memset(&pred, 0, sizeof(pred));
    pred.key.connection_generation = 7;
    pred.key.shot_sequence = 1;
    check(q2px_contact_core_note_predicted(&core, &pred, 1000) == 0,
          "zero-work: no provisional admission with master off");

    /* Master on, layer off — same strict contract. */
    cfg.master_avfx = true;
    cfg.layer = false;
    boot(&core, &cfg);
    check(!q2px_contact_core_enabled(&core), "zero-work: cl_avfx_contact 0 disables the layer");
    q2px_contact_core_begin_message(&core, 1000);
    check(!q2px_contact_core_queue_te(&core, &te), "zero-work: no queueing with layer off");
    q2px_contact_core_end_message(&core);
    check(q2px_contact_core_stats(&core)->queued == 0, "zero-work: no counters with layer off");
}

/* ------------------------------------------------------------------ */
/* 2. Transaction ordering                                             */
/* ------------------------------------------------------------------ */

static void test_transaction_ordering(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
    const q2px_contact_decision_t *d;

    /* TE_BLOOD arrives BEFORE the corroborating TE_DAMAGE_DEALT in the same
     * server message.  Nothing may resolve until the message ends. */
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    check(q2px_contact_core_queue_te(&core, &te), "ordering: TE queued");
    check(q2px_contact_core_decision_count(&core) == 0,
          "ordering: no decision before the message ends");
    q2px_contact_core_note_damage_dealt(&core, 40);
    q2px_contact_core_end_message(&core);
    check(q2px_contact_core_decision_count(&core) == 1, "ordering: one decision");
    d = decision_for_ordinal(&core, 0);
    check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
          "ordering: blood-before-damage still resolves as local");
    check_near(d ? d->confidence : 0.0f, 1.0f, 0.001f,
               "ordering: full evidence caps confidence at 1.0");

    /* Queue overflow preserves stock for the excess and never allocates. */
    {
        int i;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 2000);
        q2px_contact_core_set_actors(&core, &a, 1);
        for (i = 0; i < Q2PX_CONTACT_QUEUE_MAX + 5; i++) {
            q2px_contact_te_t t = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
            bool ok = q2px_contact_core_queue_te(&core, &t);
            if (i < Q2PX_CONTACT_QUEUE_MAX)
                check(ok, "ordering: queue accepts up to the bound");
            else
                check(!ok, "ordering: queue refuses past the bound");
        }
        check(q2px_contact_core_stats(&core)->queue_overflow == 5,
              "ordering: overflow counter is exact");
        q2px_contact_core_end_message(&core);
        check(q2px_contact_core_decision_count(&core) == Q2PX_CONTACT_QUEUE_MAX,
              "ordering: one decision per queued candidate");
    }
}

/* ------------------------------------------------------------------ */
/* 3. Confidence policy                                                */
/* ------------------------------------------------------------------ */

static void test_confidence(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    const q2px_contact_decision_t *d;

    /* Resolver alone (0.55) is below threshold: no actor, no path agreement. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 900.0f, 900.0f, 900.0f);
        te.local.have_start = false;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.55f, 0.001f,
                   "confidence: resolver alone scores 0.55");
        check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
              "confidence: 0.55 is below the 0.70 threshold");
    }

    /* Resolver + actor bounds = 0.75 -> accepted. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        te.local.have_start = false;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.75f, 0.001f,
                   "confidence: resolver + bounds scores 0.75");
        check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "confidence: 0.75 is accepted");
    }

    /* Resolver + path agreement = 0.70 exactly -> accepted at the boundary. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 900.0f, 0.0f, 0.0f);
        te.local.start[0] = 700.0f;
        te.local.start[1] = 0.0f;
        te.local.start[2] = 0.0f;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.70f, 0.001f,
                   "confidence: resolver + path scores exactly 0.70");
        check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "confidence: the threshold itself is accepted");
    }

    /* Snapshot-only evidence can never authorise an enhanced effect: without
     * a local-source item the event passes through even at a high score. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        te.local.resolver_match = false;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_note_damage_dealt(&core, 100);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.50f, 0.001f,
                   "confidence: damage + bounds without a resolver scores 0.50");
        check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
              "confidence: no local source means stock behaviour");
    }

    /* The four contributions are the exact TZ table.  Enumerate every subset
     * and assert both the arithmetic and the invariant that no combination of
     * NON-local evidence can ever reach the acceptance threshold. */
    {
        int mask;
        for (mask = 0; mask < 16; mask++) {
            const bool has_resolver = (mask & 1) != 0;
            const bool has_damage   = (mask & 2) != 0;
            const bool has_bounds   = (mask & 4) != 0;
            const bool has_path     = (mask & 8) != 0;
            float expect = 0.0f;
            q2px_contact_te_t te;
            q2px_contact_actor_t far_away = actor_at(3, 1, -9000.0f, 0.0f, 0.0f);
            q2px_contact_actor_t here = actor_at(3, 1, 100.0f, 0.0f, 0.0f);

            if (has_path && !has_resolver)
                continue;   /* the path term is only defined with a local path */

            te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
            te.local.resolver_match = has_resolver;
            te.local.have_start = has_path;
            if (has_resolver)
                expect += Q2PX_CONTACT_SCORE_RESOLVER;
            if (has_damage)
                expect += Q2PX_CONTACT_SCORE_DAMAGE_DEALT;
            if (has_bounds)
                expect += Q2PX_CONTACT_SCORE_ACTOR_BOUNDS;
            if (has_path)
                expect += Q2PX_CONTACT_SCORE_PATH_AGREE;
            if (expect > 1.0f)
                expect = 1.0f;      /* the score is capped at 1.0 */

            boot(&core, &cfg);
            q2px_contact_core_begin_message(&core, 1000);
            {
                q2px_contact_actor_t use = has_bounds ? here : far_away;
                q2px_contact_core_set_actors(&core, &use, 1);
            }
            q2px_contact_core_queue_te(&core, &te);
            if (has_damage)
                q2px_contact_core_note_damage_dealt(&core, 40);
            q2px_contact_core_end_message(&core);
            d = decision_for_ordinal(&core, 0);
            check_near(d ? d->confidence : -1.0f, expect, 0.001f,
                       "confidence: every evidence subset scores the exact TZ sum");
            if (!has_resolver)
                check(expect < Q2PX_CONTACT_SCORE_THRESHOLD,
                      "confidence: no non-resolver subset can reach the threshold");
            check(d && ((d->policy != Q2PX_CONTACT_PASS_STOCK)
                        == (expect >= Q2PX_CONTACT_SCORE_THRESHOLD)),
                  "confidence: acceptance follows the threshold exactly");
        }
    }

    /* A path that misses by more than 24 wu earns nothing. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 900.0f, 0.0f, 0.0f);
        te.local.start[0] = 700.0f;
        te.local.start[1] = 100.0f;    /* 100 wu off the ray */
        te.local.start[2] = 0.0f;
        te.local.forward[0] = 1.0f;
        te.local.forward[1] = 0.0f;
        te.local.forward[2] = 0.0f;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.55f, 0.001f,
                   "confidence: a 100 wu path miss earns no agreement term");
    }
}

/* ------------------------------------------------------------------ */
/* 4. Own-damage rejection                                             */
/* ------------------------------------------------------------------ */

/* Own-blood classifiers for the injected seam.  `classifier_at_100` answers
 * from the event position exactly as the engine one answers from the local
 * player's position and health evidence, and records that it was called: a
 * seam that is never consulted would otherwise look like a passing test. */
static bool classifier_at_100(const float pos[3], void *user)
{
    int *calls = user;
    if (calls)
        (*calls)++;
    return pos && fabsf(pos[0] - 100.0f) < 1.0f;
}

static bool classifier_never(const float pos[3], void *user)
{
    (void)pos;
    (void)user;
    return false;
}

static void test_own_blood(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();       /* cl_own_blood 1 */
    q2px_contact_config_t hidden = base_config();    /* cl_own_blood 0 */
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
    const q2px_contact_decision_t *d;

    hidden.own_blood_allowed = false;
    te.own_blood = true;

    /* cl_own_blood 0 (the PO's configuration): the local player's own blood
     * is SUPPRESSED outright.  It used to be mapped to the generic PASS_STOCK
     * pass-through, which replayed the stock burst from the player - that
     * was the reported particle crowd (PO dispatch 2026-08-28 D). */
    boot(&core, &hidden);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_note_damage_dealt(&core, 100);
    q2px_contact_core_end_message(&core);
    d = decision_for_ordinal(&core, 0);
    check(d && d->policy == Q2PX_CONTACT_SUPPRESS_ALL,
          "own blood: with own blood hidden the local player's own blood is "
          "suppressed entirely");
    check(d && d->suppress_reason == Q2PX_CONTACT_SUPPRESS_OWN_HIT_HIDDEN,
          "own blood: the suppression names its reason");
    check(d && d->own_hit, "own blood: the decision is marked as an own hit");
    check(d && d->policy != Q2PX_CONTACT_PASS_STOCK,
          "own blood: a hidden own hit is never a stock replay");
    check_near(d ? d->confidence : -1.0f, 0.0f, 0.001f,
               "own blood: scoring is skipped entirely");
    check(q2px_contact_core_stats(&core)->own_blood_rejected == 1,
          "own blood: rejection is counted");
    check(q2px_contact_core_stats(&core)->own_hit_suppressed == 1,
          "own blood: the hidden own hit is counted as suppressed");
    check(q2px_contact_core_stats(&core)->resolved_suppress == 1
          && q2px_contact_core_stats(&core)->resolved_pass == 0,
          "own blood: a suppression is never counted as a pass");
    check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
          "own blood: no target state is created");
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 0,
          "own blood: no ledger record is created");

    /* cl_own_blood 1: the player chose to SEE their own blood, so the single
     * own hit keeps its stock visual - exactly one replay, still never an
     * enhanced contact. */
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_note_damage_dealt(&core, 100);
    q2px_contact_core_end_message(&core);
    d = decision_for_ordinal(&core, 0);
    check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
          "own blood: with own blood displayed a single own hit keeps its "
          "stock visual");
    check(d && d->own_hit && d->record_id == 0,
          "own blood: the displayed own hit is still never an enhanced contact");
    check(q2px_contact_core_stats(&core)->own_blood_rejected == 1
          && q2px_contact_core_stats(&core)->resolved_replace == 0,
          "own blood: the enhanced-contact refusal does not depend on the "
          "display choice");
    check(q2px_contact_core_stats(&core)->own_hit_replayed == 1
          && q2px_contact_core_stats(&core)->own_hit_suppressed == 0,
          "own blood: the one replay is counted as such");
    check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
          "own blood: no target state is created for a displayed own hit");
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 0,
          "own blood: no ledger record is created for a displayed own hit");

    /* The local player is never a target candidate even for a foreign event. */
    {
        q2px_contact_te_t t2 = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        q2px_contact_actor_t me = actor_at(1, 1, 100.0f, 0.0f, 0.0f);
        me.is_local_player = true;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &me, 1);
        t2.local.have_start = false;
        q2px_contact_core_queue_te(&core, &t2);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check_near(d ? d->confidence : -1.0f, 0.55f, 0.001f,
                   "own blood: the local player never contributes the bounds term");
        check(d && !d->have_actor, "own blood: the local player is never a target");
    }

    /* The INJECTED classifier is the second, independent way the same event is
     * recognised: the server does not flag every own-blood event, so the
     * engine-side classifier decides from position and health evidence.  A
     * test that only sets the flag proves half the rejection. */
    {
        q2px_contact_te_t t3 = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        int calls = 0;

        boot(&core, &hidden);
        q2px_contact_core_set_own_blood_fn(&core, classifier_at_100, &calls);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &t3);
        q2px_contact_core_note_damage_dealt(&core, 100);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(calls > 0,
              "own blood: the injected classifier is actually consulted");
        check(d && d->policy == Q2PX_CONTACT_SUPPRESS_ALL
              && d->suppress_reason == Q2PX_CONTACT_SUPPRESS_OWN_HIT_HIDDEN,
              "own blood: the classifier alone suppresses an unflagged "
              "own-blood event when own blood is hidden");
        check(q2px_contact_core_stats(&core)->own_blood_rejected == 1,
              "own blood: a classifier rejection is counted the same way");
        check(q2px_contact_core_stats(&core)->own_hit_suppressed == 1,
              "own blood: a classifier suppression is counted the same way");
        check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
              "own blood: a classifier rejection creates no target state");

        /* Same classifier, own blood displayed: one stock replay, no more. */
        calls = 0;
        boot(&core, &cfg);
        q2px_contact_core_set_own_blood_fn(&core, classifier_at_100, &calls);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &t3);
        q2px_contact_core_note_damage_dealt(&core, 100);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(calls > 0 && d && d->policy == Q2PX_CONTACT_PASS_STOCK
              && d->own_hit,
              "own blood: the classifier-attributed own hit keeps one stock "
              "replay when own blood is displayed");
        check(q2px_contact_core_stats(&core)->resolved_replace == 0
              && q2px_contact_core_find_target(&core, 3, 1) == NULL,
              "own blood: a displayed classifier-attributed own hit is never "
              "enhanced");

        /* The very same event, with the classifier declining, IS accepted -
         * otherwise the case above would pass for the wrong reason. */
        boot(&core, &cfg);
        q2px_contact_core_set_own_blood_fn(&core, classifier_never, NULL);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &t3);
        q2px_contact_core_note_damage_dealt(&core, 100);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "own blood: a declining classifier leaves the contact accepted");
        check(q2px_contact_core_stats(&core)->own_blood_rejected == 0,
              "own blood: a declining classifier counts no rejection");
    }
}

/* ------------------------------------------------------------------ */
/* 5. Multiple blood events and multiple visible targets               */
/* ------------------------------------------------------------------ */

static void test_multiple_events_and_targets(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t actors[2];
    q2px_contact_te_t t1 = blood_te(Q2PX_CW_CHAINGUN, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t t2 = blood_te(Q2PX_CW_CHAINGUN, 400.0f, 0.0f, 0.0f);
    const q2px_contact_decision_t *d1, *d2;

    actors[0] = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    actors[1] = actor_at(9, 1, 400.0f, 0.0f, 0.0f);
    t2.local.start[0] = 200.0f;

    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, actors, 2);
    q2px_contact_core_queue_te(&core, &t1);
    q2px_contact_core_queue_te(&core, &t2);
    q2px_contact_core_note_damage_dealt(&core, 40);
    q2px_contact_core_end_message(&core);

    check(q2px_contact_core_decision_count(&core) == 2, "multi: two decisions");
    d1 = decision_for_ordinal(&core, 0);
    d2 = decision_for_ordinal(&core, 1);
    check(d1 && d1->have_actor && d1->actor_entity == 3,
          "multi: the first event binds to the nearer target 3");
    check(d2 && d2->have_actor && d2->actor_entity == 9,
          "multi: the second event binds to target 9");
    check(d1 && d2 && d1->record_id != d2->record_id,
          "multi: two contacts get two ledger records");
    check_near(d1 ? d1->damage_proxy : 0.0f, 20.0f, 0.01f,
               "multi: the aggregate damage is shared across accepted contacts");
    check(q2px_contact_core_find_target(&core, 3, 1) != NULL
          && q2px_contact_core_find_target(&core, 9, 1) != NULL,
          "multi: both targets acquire state");

    /* Overlapping candidates: nearest surface distance wins, then the lowest
     * entity number breaks an exact tie. */
    {
        q2px_contact_actor_t two[2];
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        two[0] = actor_at(12, 1, 100.0f, 0.0f, 0.0f);
        two[1] = actor_at(5, 1, 100.0f, 0.0f, 0.0f);
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, two, 2);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d1 = decision_for_ordinal(&core, 0);
        check(d1 && d1->actor_entity == 5,
              "multi: an exact distance tie is broken by the lowest entity number");
    }

    /* A reordered same-message batch resolves identically. */
    {
        q2px_contact_core_t core_a, core_b;
        const q2px_contact_decision_t *a1, *a2, *b1, *b2;
        q2px_contact_te_t e1 = blood_te(Q2PX_CW_CHAINGUN, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t e2 = blood_te(Q2PX_CW_CHAINGUN, 108.0f, 0.0f, 0.0f);
        q2px_contact_actor_t one = actor_at(3, 1, 104.0f, 0.0f, 0.0f);

        boot(&core_a, &cfg);
        q2px_contact_core_begin_message(&core_a, 1000);
        q2px_contact_core_set_actors(&core_a, &one, 1);
        q2px_contact_core_queue_te(&core_a, &e1);
        q2px_contact_core_queue_te(&core_a, &e2);
        q2px_contact_core_end_message(&core_a);

        boot(&core_b, &cfg);
        q2px_contact_core_begin_message(&core_b, 1000);
        q2px_contact_core_set_actors(&core_b, &one, 1);
        q2px_contact_core_queue_te(&core_b, &e2);
        q2px_contact_core_queue_te(&core_b, &e1);
        q2px_contact_core_end_message(&core_b);

        a1 = decision_near(&core_a, 100.0f);
        a2 = decision_near(&core_a, 108.0f);
        b1 = decision_near(&core_b, 100.0f);
        b2 = decision_near(&core_b, 108.0f);
        check(a1 && a2 && b1 && b2, "reorder: both events resolve in both orders");
        check(a1 && b1 && a1->seed == b1->seed,
              "reorder: the first event keeps its seed when it arrives second");
        check(a2 && b2 && a2->seed == b2->seed,
              "reorder: the second event keeps its seed when it arrives first");
        check(a1 && b1 && a1->sustained == b1->sustained,
              "reorder: sustained accumulation is arrival-order independent");
        check(a2 && b2 && a2->sustained == b2->sustained,
              "reorder: the later canonical event keeps its accumulation");
        check(a1 && b1 && a1->policy == b1->policy && a1->confidence == b1->confidence,
              "reorder: policy and confidence are identical");
    }
}

/* ------------------------------------------------------------------ */
/* 6. Unattributed pass-through                                        */
/* ------------------------------------------------------------------ */

static void test_pass_through(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 5000.0f, 5000.0f, 0.0f);
    const q2px_contact_decision_t *d;

    te.local.resolver_match = false;
    te.local.have_start = false;

    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    d = decision_for_ordinal(&core, 0);
    check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
          "pass-through: a foreign player's blood keeps the stock effect");
    check(d && d->record_id == 0, "pass-through: no ledger record");
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 0,
          "pass-through: no persistent contact");
    check(q2px_contact_core_stats(&core)->resolved_pass == 1,
          "pass-through: counted as a pass");
    check(q2px_contact_core_stats(&core)->resolved_replace == 0,
          "pass-through: never counted as a replacement");
}

/* ------------------------------------------------------------------ */
/* 7. Independent vaporization, blood and the AUGMENT_STOCK case       */
/* ------------------------------------------------------------------ */

static void test_bfg_and_augment(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t te = blood_te(Q2PX_CW_BFG, 100.0f, 0.0f, 0.0f);
    const q2px_contact_decision_t *d;
    const q2px_contact_weapon_profile_t *bfg =
        q2px_contact_weapon_profile(Q2PX_CW_BFG);

    check_near(bfg->live_blood, 0.0f, 0.0001f, "bfg: Factory live blood is exactly 0");
    check_near(bfg->corpse_blood, 0.0f, 0.0001f, "bfg: Factory corpse blood is exactly 0");
    check(bfg->vaporize, "bfg: Factory vaporize is on");

    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    d = decision_for_ordinal(&core, 0);
    check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
          "bfg: a confident local BFG contact replaces the stock blood");
    check(d && d->vaporize, "bfg: its configured vapor family is enabled");
    check(q2px_contact_core_find_target(&core, 3, 1) != NULL
          && q2px_contact_core_find_target(&core, 3, 1)->reservoir == 0.0f,
          "bfg: a BFG contact adds no corpse blood reservoir");

    /* Vaporization is additive for every weapon.  Blaster has positive live
     * and corpse blood coefficients, so enabling its vapor family must retain
     * both the live decision and the corpse reservoir/release. */
    {
        q2px_contact_config_t both = base_config();
        q2px_contact_actor_t blaster_actor =
            actor_at(8, 1, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t blaster =
            blood_te(Q2PX_CW_BLASTER, 100.0f, 0.0f, 0.0f);
        const q2px_contact_target_t *target;
        const q2px_contact_corpse_release_t *release;

        both.weapon_vaporize[Q2PX_CW_BLASTER] = true;
        boot(&core, &both);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &blaster_actor, 1);
        q2px_contact_core_queue_te(&core, &blaster);
        q2px_contact_core_note_damage_dealt(&core, 40);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        target = q2px_contact_core_find_target(&core, 8, 1);
        check(d && d->vaporize,
              "parallel: Blaster can enable vaporization on a live hit");
        check(target && target->reservoir > 0.0f,
              "parallel: Blaster vaporization retains configured corpse blood");

        blaster_actor.frame = 185;
        q2px_contact_core_observe_actors(&core, &blaster_actor, 1, 1100);
        q2px_contact_core_tick(&core, 1150);
        release = q2px_contact_core_release(&core, 0);
        check(q2px_contact_core_release_count(&core) == 1,
              "parallel: proven Blaster death produces one release");
        check(release && release->vaporize,
              "parallel: the corpse release retains Blaster vaporization");
        check(release && release->reservoir > 0.0f,
              "parallel: the same corpse release retains Blaster blood");
    }

    /* A low-confidence BFG event keeps the stock effect rather than deleting a
     * legitimate unrelated one. */
    {
        q2px_contact_te_t weak = blood_te(Q2PX_CW_BFG, 5000.0f, 5000.0f, 0.0f);
        weak.local.have_start = false;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &weak);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
              "bfg: a low-confidence BFG event stays stock");
        check(d && !d->vaporize, "bfg: no vapor without a confident local contact");
    }

    /* Blood family off + vaporization on: the stock flesh feedback is
     * intentionally preserved and only the non-blood layer is added. */
    {
        q2px_contact_config_t no_blood = base_config();
        q2px_contact_te_t bfg_te = blood_te(Q2PX_CW_BFG, 100.0f, 0.0f, 0.0f);
        no_blood.blood = false;
        boot(&core, &no_blood);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &bfg_te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_AUGMENT_STOCK,
              "augment: blood off + vapor on keeps stock and adds only vapor");
        check(d && d->vaporize, "augment: the added visual is the vapor family");
        check(q2px_contact_core_stats(&core)->resolved_augment == 1,
              "augment: counted as an augmentation");
    }

    /* Blood family off and nothing else applies: pure stock. */
    {
        q2px_contact_config_t no_blood = base_config();
        q2px_contact_te_t mg = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        no_blood.blood = false;
        boot(&core, &no_blood);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &mg);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
              "augment: blood off with no other family is plain stock");
    }

    /* A weapon the user disabled contributes nothing at all. */
    {
        q2px_contact_config_t off = base_config();
        q2px_contact_te_t mg = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        off.weapon_enable[Q2PX_CW_MACHINEGUN] = false;
        boot(&core, &off);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &mg);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_PASS_STOCK,
              "weapon gate: a disabled weapon keeps stock behaviour");
        check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
              "weapon gate: a disabled weapon creates no target state");
    }
}

/* ------------------------------------------------------------------ */
/* 8. Sustained-fire accumulation                                      */
/* ------------------------------------------------------------------ */

static void test_sustained(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    const q2px_contact_target_t *t;
    int i;
    float previous = -1.0f;

    boot(&core, &cfg);
    for (i = 0; i < 4; i++) {
        q2px_contact_te_t te = blood_te(Q2PX_CW_CHAINGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *d;
        q2px_contact_core_begin_message(&core, 1000 + (uint32_t)i * 60u);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "sustained: each chaingun contact is accepted");
        check(d && d->sustained > previous,
              "sustained: continued chaingun fire raises the accumulator");
        previous = d ? d->sustained : previous;
    }
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->sustained > 0.6f, "sustained: four chaingun hits build a real stream");
    check(t && t->wound_count == 4, "sustained: every contact is a wound source");

    /* It decays after release. */
    q2px_contact_core_tick(&core, 1000 + 4 * 60 + 700);
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->sustained <= 0.001f, "sustained: the accumulator decays to zero after release");

    /* One rocket contact cannot masquerade as a chaingun stream. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_ROCKETLAUNCHER, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *d;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->sustained == 0.0f,
              "sustained: a single rocket contact adds nothing to the accumulator");
    }

    /* Rocket: low live blood, high corpse blood. */
    {
        const q2px_contact_weapon_profile_t *rl =
            q2px_contact_weapon_profile(Q2PX_CW_ROCKETLAUNCHER);
        const q2px_contact_weapon_profile_t *cg =
            q2px_contact_weapon_profile(Q2PX_CW_CHAINGUN);
        int w;
        check(rl->live_blood < rl->corpse_blood,
              "profiles: the rocket profile is low live blood and high corpse blood");
        for (w = 0; w < Q2PX_CW_COUNT; w++) {
            const q2px_contact_weapon_profile_t *p =
                q2px_contact_weapon_profile((q2px_contact_weapon_t)w);
            if (!p->automatic || w == Q2PX_CW_CHAINGUN)
                continue;
            check(cg->live_blood > p->live_blood,
                  "profiles: chaingun is the strongest automatic live-blood profile");
        }
    }
}

/* ------------------------------------------------------------------ */
/* 9. Death evidence and corpse release                                */
/* ------------------------------------------------------------------ */

static void test_death_evidence(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    const q2px_contact_target_t *t;

    /* Evidence 2: base player death frames. */
    boot(&core, &cfg);
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_ROCKETLAUNCHER, 100.0f, 0.0f, 0.0f);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
    }
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->reservoir > 0.0f, "death: a confirmed contact fills the reservoir");
    check(t && !t->death_proven, "death: a live target is not proven dead");

    a.frame = 185;      /* inside 178..197 */
    q2px_contact_core_observe_actors(&core, &a, 1, 1100);
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->death_proven && t->ev_death_frames,
          "death: base player death frames prove death");
    q2px_contact_core_tick(&core, 1150);
    check(q2px_contact_core_release_count(&core) == 1,
          "death: proven death releases exactly one corpse event");
    check(q2px_contact_core_release(&core, 0)->reservoir > 0.0f,
          "death: the release carries the accumulated reservoir");
    q2px_contact_core_tick(&core, 1200);
    check(q2px_contact_core_release_count(&core) == 0,
          "death: a corpse is released once, never twice");
    check(q2px_contact_core_stats(&core)->corpse_released == 1,
          "death: exactly one release is counted");

    /* Plain disappearance is NOT death. */
    boot(&core, &cfg);
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_BLASTER, 100.0f, 0.0f, 0.0f);
        q2px_contact_actor_t live = actor_at(4, 1, 100.0f, 0.0f, 0.0f);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &live, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        q2px_contact_core_observe_actors(&core, NULL, 0, 1100);
        t = q2px_contact_core_find_target(&core, 4, 1);
        check(t && !t->death_proven,
              "death: plain disappearance after a weak hit is not death");
        q2px_contact_core_tick(&core, 1200);
        check(q2px_contact_core_release_count(&core) == 0,
              "death: no phantom corpse pool without death evidence");
    }

    /* Evidence 1: a correlated gib event proves death on its own. */
    boot(&core, &cfg);
    {
        q2px_contact_te_t gib = blood_te(Q2PX_CW_ROCKETLAUNCHER, 100.0f, 0.0f, 0.0f);
        q2px_contact_actor_t live = actor_at(6, 1, 100.0f, 0.0f, 0.0f);
        gib.kind = Q2PX_CONTACT_TE_MOREBLOOD;
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &live, 1);
        q2px_contact_core_queue_te(&core, &gib);
        q2px_contact_core_end_message(&core);
        t = q2px_contact_core_find_target(&core, 6, 1);
        check(t && t->ev_gib, "death: TE_MOREBLOOD records gib evidence");
        q2px_contact_core_observe_actors(&core, NULL, 0, 1100);
        t = q2px_contact_core_find_target(&core, 6, 1);
        check(t && t->death_proven, "death: gib evidence proves death");
        q2px_contact_core_tick(&core, 1150);
        check(q2px_contact_core_release_count(&core) == 1,
              "death: a gibbed target releases its corpse event");
    }

    /* Evidence 3: a known base-monster death-frame table. */
    boot(&core, &cfg);
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_SHOTGUN, 300.0f, 0.0f, 0.0f);
        q2px_contact_actor_t mon = actor_at(11, 2, 300.0f, 0.0f, 0.0f);
        mon.base_player_model = false;
        mon.have_death_frames = true;
        mon.death_frame_first = 60;
        mon.death_frame_last = 72;
        mon.frame = 5;
        te.local.start[0] = 100.0f;
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &mon, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        q2px_contact_core_observe_actors(&core, &mon, 1, 1050);
        t = q2px_contact_core_find_target(&core, 11, 2);
        check(t && !t->death_proven, "death: a live monster frame is not death");
        mon.frame = 65;
        q2px_contact_core_observe_actors(&core, &mon, 1, 1100);
        t = q2px_contact_core_find_target(&core, 11, 2);
        check(t && t->death_proven && t->ev_death_frames,
              "death: the monster death-frame table proves death");
    }

    /* Evidence 4: disappearance immediately after a locally confirmed lethal
     * sequence, but only while the entity was still in the received PVS. */
    boot(&core, &cfg);
    {
        q2px_contact_actor_t live = actor_at(8, 3, 100.0f, 0.0f, 0.0f);
        int i;
        for (i = 0; i < 2; i++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_ROCKETLAUNCHER, 100.0f, 0.0f, 0.0f);
            q2px_contact_core_begin_message(&core, 1000 + (uint32_t)i * 20u);
            q2px_contact_core_set_actors(&core, &live, 1);
            q2px_contact_core_queue_te(&core, &te);
            q2px_contact_core_end_message(&core);
        }
        t = q2px_contact_core_find_target(&core, 8, 3);
        check(t && t->burst_damage >= Q2PX_CONTACT_LETHAL_DAMAGE,
              "death: two rocket contacts are a locally confirmed lethal sequence");
        q2px_contact_core_observe_actors(&core, NULL, 0, 1100);
        t = q2px_contact_core_find_target(&core, 8, 3);
        check(t && t->death_proven && t->ev_lethal_disappearance,
              "death: disappearance right after a lethal sequence proves death");
    }

    /* The same disappearance long after the lethal window does not. */
    boot(&core, &cfg);
    {
        q2px_contact_actor_t live = actor_at(8, 3, 100.0f, 0.0f, 0.0f);
        int i;
        for (i = 0; i < 2; i++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_ROCKETLAUNCHER, 100.0f, 0.0f, 0.0f);
            q2px_contact_core_begin_message(&core, 1000 + (uint32_t)i * 20u);
            q2px_contact_core_set_actors(&core, &live, 1);
            q2px_contact_core_queue_te(&core, &te);
            q2px_contact_core_end_message(&core);
        }
        q2px_contact_core_observe_actors(&core, NULL, 0, 1000 + 20 + 5000);
        t = q2px_contact_core_find_target(&core, 8, 3);
        check(t && !t->death_proven,
              "death: a late disappearance is a PVS loss, not a death");
    }
}

/* ------------------------------------------------------------------ */
/* 10. Entity reuse                                                    */
/* ------------------------------------------------------------------ */

static void test_entity_reuse(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t te = blood_te(Q2PX_CW_SHOTGUN, 100.0f, 0.0f, 0.0f);

    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    check(q2px_contact_core_find_target(&core, 3, 1) != NULL,
          "reuse: generation 1 has target state");
    check(q2px_contact_core_find_target(&core, 3, 2) == NULL,
          "reuse: the same entity number at another generation is a different target");

    /* A neighbour target and a same-number/other-generation target must both
     * survive an invalidation that is not theirs. */
    {
        q2px_contact_actor_t other = actor_at(9, 1, 400.0f, 0.0f, 0.0f);
        q2px_contact_te_t t9 = blood_te(Q2PX_CW_SHOTGUN, 400.0f, 0.0f, 0.0f);
        t9.local.start[0] = 200.0f;
        q2px_contact_core_begin_message(&core, 1010);
        q2px_contact_core_set_actors(&core, &other, 1);
        q2px_contact_core_queue_te(&core, &t9);
        q2px_contact_core_end_message(&core);
        check(q2px_contact_core_find_target(&core, 9, 1) != NULL,
              "reuse: a second target exists before the invalidation");
    }
    q2px_contact_core_invalidate_entity(&core, 3, 2);
    check(q2px_contact_core_find_target(&core, 3, 1) != NULL,
          "reuse: invalidating another generation of the same slot spares this one");
    q2px_contact_core_invalidate_entity(&core, 3, 1);
    check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
          "reuse: invalidating the old identity drops its target state");
    check(q2px_contact_core_find_target(&core, 9, 1) != NULL,
          "reuse: an unrelated target is untouched by the invalidation");
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 1,
          "reuse: only the bound ledger record is dropped with the identity");

    /* A reused slot never inherits wounds or a reservoir. */
    {
        q2px_contact_actor_t reborn = actor_at(3, 2, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t t2 = blood_te(Q2PX_CW_SHOTGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_target_t *t;
        q2px_contact_core_begin_message(&core, 2000);
        q2px_contact_core_set_actors(&core, &reborn, 1);
        q2px_contact_core_queue_te(&core, &t2);
        q2px_contact_core_end_message(&core);
        t = q2px_contact_core_find_target(&core, 3, 2);
        check(t && t->wound_count == 1,
              "reuse: the reborn identity starts from one fresh wound");
    }

    /* An incompatible model identity change invalidates the target. */
    {
        q2px_contact_actor_t changed = actor_at(3, 2, 100.0f, 0.0f, 0.0f);
        changed.model_id = 0xDEADBEEFu;
        q2px_contact_core_observe_actors(&core, &changed, 1, 2100);
        check(q2px_contact_core_find_target(&core, 3, 2) == NULL,
              "reuse: an incompatible model identity change drops the target");
    }

    /* A new connection generation starts from nothing. */
    {
        q2px_contact_config_t next = base_config();
        q2px_contact_actor_t b = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t t3 = blood_te(Q2PX_CW_SHOTGUN, 100.0f, 0.0f, 0.0f);
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &b, 1);
        q2px_contact_core_queue_te(&core, &t3);
        q2px_contact_core_end_message(&core);
        check(q2px_contact_core_find_target(&core, 3, 1) != NULL,
              "reuse: target exists before the reconnect");
        next.connection_generation = 8;
        q2px_contact_core_configure(&core, &next);
        check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
              "reuse: a new connection generation starts from nothing");
        check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 0,
              "reuse: no record survives a reconnect");
    }
}

/* ------------------------------------------------------------------ */
/* 11. Lifetime and deterministic eviction                             */
/* ------------------------------------------------------------------ */

static void test_lifetime_and_eviction(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_predicted_contact_t pred;
    uint32_t first_id, id;
    int i;

    /* Every provisional record reaches zero. */
    boot(&core, &cfg);
    memset(&pred, 0, sizeof(pred));
    pred.key.connection_generation = 7;
    pred.key.command_number = 100;
    pred.key.shot_sequence = 1;
    pred.key.weapon_group = Q2PX_CW_RAILGUN;
    pred.admit_ms = 1000;
    pred.pos[0] = 100.0f;
    id = q2px_contact_core_note_predicted(&core, &pred, 1000);
    check(id != 0, "lifetime: a provisional record is admitted");
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_PROVISIONAL) == 1,
          "lifetime: exactly one provisional record");
    q2px_contact_core_tick(&core, 1000 + 320);
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_FADING) == 1,
          "lifetime: a provisional past its deadline starts fading");
    check(q2px_contact_core_stats(&core)->provisional_expired == 1,
          "lifetime: the expiry is counted");
    q2px_contact_core_tick(&core, 1000 + 320 + 200);
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_FADING) == 0,
          "lifetime: a faded record is fully reclaimed");
    check(q2px_contact_core_find_record(&core, id) == NULL,
          "lifetime: the reclaimed record id is gone");

    /* Deterministic eviction: the oldest provisional loses first. */
    boot(&core, &cfg);
    first_id = 0;
    for (i = 0; i < Q2PX_CONTACT_RECORD_MAX; i++) {
        memset(&pred, 0, sizeof(pred));
        pred.key.connection_generation = 7;
        pred.key.command_number = 1000u + (uint32_t)i;
        pred.key.shot_sequence = (uint32_t)i + 1u;
        pred.key.weapon_group = Q2PX_CW_MACHINEGUN;
        pred.admit_ms = 10000u + (uint32_t)i;
        id = q2px_contact_core_note_predicted(&core, &pred, 10000u + (uint32_t)i);
        check(id != 0, "eviction: the pool fills without refusing");
        if (i == 0)
            first_id = id;
    }
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_PROVISIONAL)
          == Q2PX_CONTACT_RECORD_MAX, "eviction: the pool is exactly full");
    memset(&pred, 0, sizeof(pred));
    pred.key.connection_generation = 7;
    pred.key.command_number = 99999;
    pred.key.shot_sequence = 99999;
    pred.key.weapon_group = Q2PX_CW_MACHINEGUN;
    pred.admit_ms = 20000;
    id = q2px_contact_core_note_predicted(&core, &pred, 20000);
    check(id != 0, "eviction: one more admission succeeds by evicting");
    check(q2px_contact_core_stats(&core)->records_evicted == 1,
          "eviction: exactly one record was evicted");
    check(q2px_contact_core_find_record(&core, first_id) == NULL,
          "eviction: the OLDEST provisional is the one that was evicted");

    /* Target eviction is bounded by the effective cap. */
    {
        q2px_contact_config_t small = base_config();
        small.max_targets = 2;
        boot(&core, &small);
        for (i = 0; i < 3; i++) {
            q2px_contact_actor_t a = actor_at(20 + i, 1, 100.0f * (float)i, 0.0f, 0.0f);
            q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN,
                                            100.0f * (float)i, 0.0f, 0.0f);
            te.local.start[0] = 100.0f * (float)i - 200.0f;
            q2px_contact_core_begin_message(&core, 1000u + (uint32_t)i * 100u);
            q2px_contact_core_set_actors(&core, &a, 1);
            q2px_contact_core_queue_te(&core, &te);
            q2px_contact_core_end_message(&core);
        }
        check(q2px_contact_core_find_target(&core, 20, 1) == NULL,
              "eviction: the least recently contacted target is evicted first");
        check(q2px_contact_core_find_target(&core, 21, 1) != NULL
              && q2px_contact_core_find_target(&core, 22, 1) != NULL,
              "eviction: the cap is respected exactly");
        check(q2px_contact_core_stats(&core)->targets_evicted == 1,
              "eviction: one target eviction is counted");
    }

    /* A whole transaction is clamped before records are spawned. */
    {
        q2px_contact_config_t low = base_config();
        q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        low.quality = 0;                 /* Low -> accept budget 8 */
        boot(&core, &low);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        for (i = 0; i < 20; i++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_CHAINGUN, 100.0f, 0.0f, 0.0f);
            te.pos[1] = (float)i;
            q2px_contact_core_queue_te(&core, &te);
        }
        q2px_contact_core_end_message(&core);
        check(q2px_contact_core_stats(&core)->resolved_replace == Q2PX_CONTACT_ACCEPT_LOW,
              "clamp: the Low tier accepts exactly its transaction budget");
        check(q2px_contact_core_stats(&core)->transaction_clamped
              == 20u - (uint32_t)Q2PX_CONTACT_ACCEPT_LOW,
              "clamp: the excess is counted and kept on stock behaviour");
        check(q2px_contact_core_decision_count(&core) == 20,
              "clamp: every queued candidate still gets one decision");
    }
}

/* ------------------------------------------------------------------ */
/* 12. Reconciliation                                                  */
/* ------------------------------------------------------------------ */

static q2px_predicted_contact_key_t make_key(void)
{
    q2px_predicted_contact_key_t k;
    memset(&k, 0, sizeof(k));
    k.connection_generation = 7;
    k.command_number = 4242;
    k.shot_sequence = 17;
    k.subimpact = 3;
    k.weapon_group = Q2PX_CW_RAILGUN;
    return k;
}

static void run_reconciliation_at_rtt(int rtt_ms, const char *label)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_predicted_contact_key_t key = make_key();
    q2px_predicted_contact_t pred;
    const q2px_contact_decision_t *d;
    char name[192];
    uint32_t predicted_seed, predicted_id;
    float predicted_strength;
    uint32_t server_seed;
    float server_strength;
    int deadline;

    cfg.effective_rtt_ms = rtt_ms;

    /* ---- predicted first, then the server confirms the same contact ---- */
    boot(&core, &cfg);
    deadline = q2px_contact_core_deadline_ms(&core);
    snprintf(name, sizeof(name), "%s: deadline is clamped into [300,2000]", label);
    check(deadline >= Q2PX_CONTACT_DEADLINE_MIN_MS
          && deadline <= Q2PX_CONTACT_DEADLINE_MAX_MS, name);

    memset(&pred, 0, sizeof(pred));
    pred.key = key;
    pred.flesh = true;
    pred.pos[0] = 100.0f;
    pred.dir[2] = 1.0f;
    pred.have_actor = true;
    pred.actor_entity = 3;
    pred.actor_generation = 1;
    pred.admit_ms = 1000;
    predicted_id = q2px_contact_core_note_predicted(&core, &pred, 1000);
    snprintf(name, sizeof(name), "%s: predicted contact is admitted provisionally", label);
    check(predicted_id != 0, name);
    snprintf(name, sizeof(name), "%s: a provisional record charges no reservoir", label);
    check(q2px_contact_core_find_target(&core, 3, 1) == NULL, name);

    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_RAILGUN, 100.0f, 0.0f, 0.0f);
        te.have_prediction = true;
        te.prediction_key = key;
        te.prediction_resolution = Q2PX_PREDICTION_MATCHED_PREDICTED;
        q2px_contact_core_begin_message(&core, 1050);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_note_damage_dealt(&core, 40);
        q2px_contact_core_end_message(&core);
    }
    d = decision_for_ordinal(&core, 0);
    snprintf(name, sizeof(name), "%s: confirmation upgrades the SAME record in place", label);
    check(d && d->record_id == predicted_id && !d->record_is_new, name);
    snprintf(name, sizeof(name), "%s: exactly one committed record exists", label);
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 1, name);
    snprintf(name, sizeof(name), "%s: no provisional survives the confirmation", label);
    check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_PROVISIONAL) == 0, name);
    predicted_seed = d ? d->seed : 0;
    predicted_strength = d ? d->damage_proxy : 0.0f;

    /* A second confirmation of the same key never charges again. */
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_RAILGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_target_t *before = q2px_contact_core_find_target(&core, 3, 1);
        float reservoir_before = before ? before->reservoir : 0.0f;
        const q2px_contact_target_t *after;
        const q2px_contact_record_t *rec_before =
            q2px_contact_core_find_record(&core, predicted_id);
        float proxy_before = rec_before ? rec_before->damage_proxy : -1.0f;
        const q2px_contact_record_t *rec_after;
        snprintf(name, sizeof(name), "%s: the committed record recorded its charge once", label);
        check_near(proxy_before, 40.0f, 0.001f, name);
        te.have_prediction = true;
        te.prediction_key = key;
        te.prediction_resolution = Q2PX_PREDICTION_MATCHED_PREDICTED;
        q2px_contact_core_begin_message(&core, 1100);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        /* A much larger aggregate: a second charge would be visible. */
        q2px_contact_core_note_damage_dealt(&core, 200);
        q2px_contact_core_end_message(&core);
        after = q2px_contact_core_find_target(&core, 3, 1);
        rec_after = q2px_contact_core_find_record(&core, predicted_id);
        snprintf(name, sizeof(name), "%s: a repeated confirmation adds no second charge", label);
        check(after && after->reservoir == reservoir_before, name);
        snprintf(name, sizeof(name), "%s: a repeated confirmation never rewrites the damage proxy", label);
        check(rec_after && rec_after->damage_proxy == proxy_before, name);
        snprintf(name, sizeof(name), "%s: the duplicate commit is counted and blocked", label);
        check(q2px_contact_core_stats(&core)->duplicate_commit_blocked >= 1, name);
        snprintf(name, sizeof(name), "%s: still exactly one committed record", label);
        check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 1, name);
    }

    /* ---- server first, no prediction at all ---- */
    {
        q2px_contact_core_t core2;
        q2px_contact_te_t te = blood_te(Q2PX_CW_RAILGUN, 100.0f, 0.0f, 0.0f);
        boot(&core2, &cfg);
        te.have_prediction = true;
        te.prediction_key = key;
        te.prediction_resolution = Q2PX_PREDICTION_MATCHED_SERVER_ONLY;
        /* A deliberately different wall time: a keyed contact's seed must come
         * from the KEY, never from when the packet happened to arrive. */
        q2px_contact_core_begin_message(&core2, 8000);
        q2px_contact_core_set_actors(&core2, &a, 1);
        q2px_contact_core_queue_te(&core2, &te);
        q2px_contact_core_note_damage_dealt(&core2, 40);
        q2px_contact_core_end_message(&core2);
        d = decision_for_ordinal(&core2, 0);
        snprintf(name, sizeof(name), "%s: the server-only path commits one new record", label);
        check(d && d->record_is_new && d->record_id != 0, name);
        snprintf(name, sizeof(name), "%s: server-first leaves exactly one committed record", label);
        check(q2px_contact_core_record_count(&core2, Q2PX_CONTACT_RECORD_COMMITTED) == 1, name);
        server_seed = d ? d->seed : 1;
        server_strength = d ? d->damage_proxy : -1.0f;
    }

    snprintf(name, sizeof(name), "%s: predicted-first and server-first converge on the same seed", label);
    check(predicted_seed == server_seed && predicted_seed != 0, name);
    snprintf(name, sizeof(name), "%s: predicted-first and server-first converge on the same strength", label);
    check_near(predicted_strength, server_strength, 0.001f, name);

    /* ---- rejected prediction leaves no residue ---- */
    {
        q2px_contact_core_t core3;
        uint32_t rid;
        const q2px_contact_record_t *rec;
        boot(&core3, &cfg);
        memset(&pred, 0, sizeof(pred));
        pred.key = key;
        pred.flesh = true;
        pred.pos[0] = 100.0f;
        pred.have_actor = true;
        pred.actor_entity = 3;
        pred.actor_generation = 1;
        pred.admit_ms = 1000;
        rid = q2px_contact_core_note_predicted(&core3, &pred, 1000);
        q2px_contact_core_note_resolution(&core3, &key, Q2PX_PREDICTION_REJECTED,
                                          NULL, 1040);
        rec = q2px_contact_core_find_record(&core3, rid);
        snprintf(name, sizeof(name), "%s: a rejected prediction fades", label);
        check(rec && rec->state == Q2PX_CONTACT_RECORD_FADING, name);
        snprintf(name, sizeof(name), "%s: the fade window is 80..150 ms", label);
        check(rec && rec->fade_end_ms - 1040u >= Q2PX_CONTACT_FADE_MIN_MS
              && rec->fade_end_ms - 1040u <= Q2PX_CONTACT_FADE_MAX_MS, name);
        snprintf(name, sizeof(name), "%s: a rejected prediction leaves no reservoir", label);
        check(q2px_contact_core_find_target(&core3, 3, 1) == NULL, name);
        q2px_contact_core_tick(&core3, 1040 + 200);
        snprintf(name, sizeof(name), "%s: a rejected prediction leaves no persistent mark", label);
        check(q2px_contact_core_record_count(&core3, Q2PX_CONTACT_RECORD_COMMITTED) == 0
              && q2px_contact_core_record_count(&core3, Q2PX_CONTACT_RECORD_FADING) == 0, name);
        q2px_contact_core_tick(&core3, 1040 + 400);
        snprintf(name, sizeof(name), "%s: a rejected prediction releases no corpse", label);
        check(q2px_contact_core_release_count(&core3) == 0, name);
    }

    /* ---- correction mismatch: small re-anchors, large replaces ---- */
    {
        q2px_contact_core_t core4;
        q2px_contact_confirmation_t conf;
        uint32_t rid;
        const q2px_contact_record_t *rec;

        boot(&core4, &cfg);
        memset(&pred, 0, sizeof(pred));
        pred.key = key;
        pred.flesh = true;
        pred.pos[0] = 100.0f;
        pred.have_actor = true;
        pred.actor_entity = 3;
        pred.actor_generation = 1;
        pred.admit_ms = 1000;
        rid = q2px_contact_core_note_predicted(&core4, &pred, 1000);

        memset(&conf, 0, sizeof(conf));
        conf.pos[0] = 110.0f;               /* 10 wu, inside 24 wu */
        conf.have_actor = true;
        conf.actor_entity = 3;
        conf.actor_generation = 1;
        q2px_contact_core_note_resolution(&core4, &key,
                                          Q2PX_PREDICTION_MATCHED_PREDICTED,
                                          &conf, 1050);
        rec = q2px_contact_core_find_record(&core4, rid);
        snprintf(name, sizeof(name), "%s: a <=24 wu correction re-anchors the same record", label);
        check(rec && rec->state == Q2PX_CONTACT_RECORD_COMMITTED
              && rec->reanchor_active, name);
        snprintf(name, sizeof(name), "%s: the re-anchor completes within 50 ms", label);
        check(rec && rec->reanchor_end_ms == 1050u + Q2PX_CONTACT_REANCHOR_MS, name);
        q2px_contact_core_tick(&core4, 1050 + Q2PX_CONTACT_REANCHOR_MS);
        rec = q2px_contact_core_find_record(&core4, rid);
        snprintf(name, sizeof(name), "%s: the re-anchor ends on time", label);
        check(rec && !rec->reanchor_active, name);

        boot(&core4, &cfg);
        rid = q2px_contact_core_note_predicted(&core4, &pred, 1000);
        memset(&conf, 0, sizeof(conf));
        conf.pos[0] = 400.0f;               /* 300 wu, far outside */
        conf.have_actor = true;
        conf.actor_entity = 3;
        conf.actor_generation = 1;
        q2px_contact_core_note_resolution(&core4, &key,
                                          Q2PX_PREDICTION_MATCHED_PREDICTED,
                                          &conf, 1050);
        rec = q2px_contact_core_find_record(&core4, rid);
        snprintf(name, sizeof(name), "%s: a large correction fades instead of dragging the decal", label);
        check(rec && rec->state == Q2PX_CONTACT_RECORD_FADING, name);
        snprintf(name, sizeof(name), "%s: a large correction commits nothing in place", label);
        check(q2px_contact_core_record_count(&core4, Q2PX_CONTACT_RECORD_COMMITTED) == 0, name);

        /* Cross-actor mismatch behaves the same way. */
        boot(&core4, &cfg);
        rid = q2px_contact_core_note_predicted(&core4, &pred, 1000);
        memset(&conf, 0, sizeof(conf));
        conf.pos[0] = 100.0f;
        conf.have_actor = true;
        conf.actor_entity = 9;              /* a different actor entirely */
        conf.actor_generation = 1;
        q2px_contact_core_note_resolution(&core4, &key,
                                          Q2PX_PREDICTION_MATCHED_PREDICTED,
                                          &conf, 1050);
        rec = q2px_contact_core_find_record(&core4, rid);
        snprintf(name, sizeof(name), "%s: a cross-actor correction fades the provisional", label);
        check(rec && rec->state == Q2PX_CONTACT_RECORD_FADING, name);
    }

    /* ---- prediction gate closed ---- */
    {
        q2px_contact_core_t core5;
        q2px_contact_config_t closed = cfg;
        uint32_t rid;
        const q2px_contact_decision_t *dd;

        boot(&core5, &cfg);
        memset(&pred, 0, sizeof(pred));
        pred.key = key;
        pred.pos[0] = 100.0f;
        pred.have_actor = true;
        pred.actor_entity = 3;
        pred.actor_generation = 1;
        pred.admit_ms = 1000;
        rid = q2px_contact_core_note_predicted(&core5, &pred, 1000);
        check(rid != 0, "gate: an open gate admits");

        closed.prediction_gate_open = false;
        q2px_contact_core_configure(&core5, &closed);
        snprintf(name, sizeof(name), "%s: closing the gate does not hard-clear in-flight records", label);
        check(q2px_contact_core_find_record(&core5, rid) != NULL, name);
        {
            q2px_predicted_contact_key_t k2 = key;
            k2.shot_sequence = 99;
            memset(&pred, 0, sizeof(pred));
            pred.key = k2;
            pred.pos[0] = 100.0f;
            pred.admit_ms = 1010;
            snprintf(name, sizeof(name), "%s: a closed gate admits no NEW provisional", label);
            check(q2px_contact_core_note_predicted(&core5, &pred, 1010) == 0, name);
        }
        {
            q2px_contact_te_t te = blood_te(Q2PX_CW_RAILGUN, 100.0f, 0.0f, 0.0f);
            te.have_prediction = true;
            te.prediction_key = key;
            te.prediction_resolution = Q2PX_PREDICTION_MATCHED_PREDICTED;
            q2px_contact_core_begin_message(&core5, 1050);
            q2px_contact_core_set_actors(&core5, &a, 1);
            q2px_contact_core_queue_te(&core5, &te);
            q2px_contact_core_end_message(&core5);
            dd = decision_for_ordinal(&core5, 0);
            snprintf(name, sizeof(name), "%s: an in-flight record still reconciles with the gate closed", label);
            check(dd && dd->record_id == rid && !dd->record_is_new, name);
        }
        {
            /* And the server-confirmed path remains complete. */
            q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
            q2px_contact_core_begin_message(&core5, 1100);
            q2px_contact_core_set_actors(&core5, &a, 1);
            q2px_contact_core_queue_te(&core5, &te);
            q2px_contact_core_end_message(&core5);
            dd = decision_for_ordinal(&core5, 0);
            snprintf(name, sizeof(name), "%s: the confirmed path is complete with prediction off", label);
            check(dd && dd->policy == Q2PX_CONTACT_REPLACE_STOCK, name);
        }
    }

    /* ---- a key from another connection generation is never ours ---- */
    {
        q2px_contact_core_t core6;
        q2px_predicted_contact_key_t stale = key;
        boot(&core6, &cfg);
        stale.connection_generation = 999;
        memset(&pred, 0, sizeof(pred));
        pred.key = stale;
        pred.pos[0] = 100.0f;
        pred.admit_ms = 1000;
        snprintf(name, sizeof(name), "%s: a key from another connection generation is refused", label);
        check(q2px_contact_core_note_predicted(&core6, &pred, 1000) == 0, name);
        snprintf(name, sizeof(name), "%s: the identity rejection is counted", label);
        check(q2px_contact_core_stats(&core6)->identity_rejected == 1, name);
    }
}

static void test_reconciliation(void)
{
    run_reconciliation_at_rtt(0,   "rtt0");
    run_reconciliation_at_rtt(20,  "rtt20");
    run_reconciliation_at_rtt(600, "rtt600");
}

/* ------------------------------------------------------------------ */
/* 12a. Local-player hit suppression (PO dispatch 2026-08-28 D)        */
/*      own / foreign / unattributed x TE_BLOOD / TE_MOREBLOOD x       */
/*      cl_own_blood off / on, multi-pellet coalescing, and the        */
/*      prediction-confirmation de-dup with own pellets in the message */
/* ------------------------------------------------------------------ */

typedef enum {
    SRC_OWN_FLAG = 0,       /* the queued own_blood flag says LOCAL victim  */
    SRC_OWN_CLASSIFIER,     /* only the injected own-hit classifier says so */
    SRC_FOREIGN,            /* another actor bleeds, not from our weapon    */
    SRC_UNATTRIBUTED,       /* far away, no resolver, no actor              */
    SRC_LOCAL_OWNED,        /* our confident local weapon contact           */
    SRC_COUNT
} own_src_t;

typedef struct {
    int pass, replace, augment, suppress, hidden, coalesced;
} policy_tally_t;

static policy_tally_t tally(const q2px_contact_core_t *core)
{
    policy_tally_t t;
    uint32_t i;
    memset(&t, 0, sizeof(t));
    for (i = 0; i < q2px_contact_core_decision_count(core); i++) {
        const q2px_contact_decision_t *d = q2px_contact_core_decision(core, i);
        switch (d->policy) {
        case Q2PX_CONTACT_PASS_STOCK:    t.pass++;    break;
        case Q2PX_CONTACT_REPLACE_STOCK: t.replace++; break;
        case Q2PX_CONTACT_AUGMENT_STOCK: t.augment++; break;
        case Q2PX_CONTACT_SUPPRESS_ALL:
            t.suppress++;
            if (d->suppress_reason == Q2PX_CONTACT_SUPPRESS_OWN_HIT_HIDDEN)
                t.hidden++;
            else if (d->suppress_reason
                     == Q2PX_CONTACT_SUPPRESS_OWN_HIT_COALESCED)
                t.coalesced++;
            break;
        default:
            /* Other policies (e.g. the material veto) are not this tally's
             * subject; they are simply not one of the counted four. */
            break;
        }
    }
    return t;
}

static void test_own_hit_matrix(void)
{
    q2px_contact_core_t core;
    int src, kind, allowed, p;
    char name[192];

    /* ---- the full source x kind x cvar matrix, one event per message ---- */
    for (src = 0; src < SRC_COUNT; src++)
    for (kind = 0; kind < 2; kind++)
    for (allowed = 0; allowed < 2; allowed++) {
        q2px_contact_config_t cfg = base_config();
        q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *d;
        const q2px_contact_stats_t *st;
        policy_tally_t t;
        int calls = 0;
        const bool is_own = (src == SRC_OWN_FLAG || src == SRC_OWN_CLASSIFIER);
        const bool is_gib = (kind == 1);
        const char *label;

        cfg.own_blood_allowed = allowed != 0;
        te.kind = is_gib ? Q2PX_CONTACT_TE_MOREBLOOD : Q2PX_CONTACT_TE_BLOOD;
        switch (src) {
        case SRC_OWN_FLAG:
            te.own_blood = true;
            label = "own(flag)";
            break;
        case SRC_OWN_CLASSIFIER:
            label = "own(classifier)";
            break;
        case SRC_FOREIGN:
            te.local.resolver_match = false;
            te.local.have_start = false;
            label = "foreign";
            break;
        case SRC_UNATTRIBUTED:
            te.local.resolver_match = false;
            te.local.have_start = false;
            te.pos[0] = 5000.0f;
            te.pos[1] = 5000.0f;
            label = "unattributed";
            break;
        default:
            label = "local-owned";
            break;
        }

        boot(&core, &cfg);
        if (src == SRC_OWN_CLASSIFIER)
            q2px_contact_core_set_own_blood_fn(&core, classifier_at_100, &calls);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        st = q2px_contact_core_stats(&core);
        t = tally(&core);

        snprintf(name, sizeof(name),
                 "matrix %s/%s/cl_own_blood %d: exactly one decision",
                 label, is_gib ? "MOREBLOOD" : "BLOOD", allowed);
        check(q2px_contact_core_decision_count(&core) == 1 && d != NULL, name);
        snprintf(name, sizeof(name),
                 "matrix %s/%s/cl_own_blood %d: the kind survives the decision",
                 label, is_gib ? "MOREBLOOD" : "BLOOD", allowed);
        check(d && d->gib_evidence == is_gib, name);

        if (is_own) {
            snprintf(name, sizeof(name),
                     "matrix %s/%s/cl_own_blood %d: zero enhanced contact blood",
                     label, is_gib ? "MOREBLOOD" : "BLOOD", allowed);
            check(t.replace == 0 && t.augment == 0 && d && d->record_id == 0
                  && st->resolved_replace == 0 && st->own_blood_rejected == 1
                  && q2px_contact_core_find_target(&core, 3, 1) == NULL
                  && q2px_contact_core_record_count(
                         &core, Q2PX_CONTACT_RECORD_COMMITTED) == 0, name);
            snprintf(name, sizeof(name),
                     "matrix %s/%s/cl_own_blood %d: marked as an own hit",
                     label, is_gib ? "MOREBLOOD" : "BLOOD", allowed);
            check(d && d->own_hit, name);
            if (src == SRC_OWN_CLASSIFIER) {
                snprintf(name, sizeof(name),
                         "matrix %s/%s/cl_own_blood %d: the classifier was "
                         "consulted", label, is_gib ? "MOREBLOOD" : "BLOOD",
                         allowed);
                check(calls > 0, name);
            }
            if (!allowed) {
                snprintf(name, sizeof(name),
                         "matrix %s/%s/cl_own_blood 0: zero stock replay - "
                         "SUPPRESS_ALL/HIDDEN", label,
                         is_gib ? "MOREBLOOD" : "BLOOD");
                check(t.pass == 0 && t.suppress == 1 && t.hidden == 1
                      && st->resolved_pass == 0 && st->own_hit_suppressed == 1
                      && st->own_hit_replayed == 0, name);
            } else {
                snprintf(name, sizeof(name),
                         "matrix %s/%s/cl_own_blood 1: exactly one stock replay",
                         label, is_gib ? "MOREBLOOD" : "BLOOD");
                check(t.pass == 1 && t.suppress == 0
                      && st->resolved_pass == 1 && st->own_hit_replayed == 1
                      && st->own_hit_suppressed == 0, name);
            }
        } else if (src == SRC_LOCAL_OWNED) {
            snprintf(name, sizeof(name),
                     "matrix %s/%s/cl_own_blood %d: our own weapon contact is "
                     "enhanced regardless of the display choice", label,
                     is_gib ? "MOREBLOOD" : "BLOOD", allowed);
            check(t.replace == 1 && t.pass == 0 && t.suppress == 0
                  && d && d->record_id != 0 && !d->own_hit
                  && st->own_blood_rejected == 0, name);
        } else {
            snprintf(name, sizeof(name),
                     "matrix %s/%s/cl_own_blood %d: exactly one stock fallback, "
                     "untouched by the display choice", label,
                     is_gib ? "MOREBLOOD" : "BLOOD", allowed);
            check(t.pass == 1 && t.suppress == 0 && t.replace == 0
                  && d && !d->own_hit && d->record_id == 0
                  && st->resolved_pass == 1 && st->own_blood_rejected == 0
                  && st->own_hit_suppressed == 0 && st->own_hit_coalesced == 0
                  && st->own_hit_replayed == 0, name);
        }
    }

    /* ---- multi-pellet delivery: 12 own-hit TEs in ONE message ---- */
    for (allowed = 0; allowed < 2; allowed++) {
        q2px_contact_config_t cfg = base_config();
        q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        const q2px_contact_stats_t *st;
        policy_tally_t t;

        cfg.own_blood_allowed = allowed != 0;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        for (p = 0; p < 12; p++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_SUPERSHOTGUN,
                                            100.0f, 0.0f, 0.0f);
            te.pos[1] = 3.0f * (float)p;
            te.own_blood = true;
            check(q2px_contact_core_queue_te(&core, &te),
                  "pellets: every pellet is queued");
        }
        q2px_contact_core_end_message(&core);
        st = q2px_contact_core_stats(&core);
        t = tally(&core);
        snprintf(name, sizeof(name),
                 "pellets/cl_own_blood %d: one decision per pellet", allowed);
        check(q2px_contact_core_decision_count(&core) == 12, name);
        snprintf(name, sizeof(name),
                 "pellets/cl_own_blood %d: no pellet becomes an enhanced "
                 "contact", allowed);
        check(t.replace == 0 && t.augment == 0
              && st->own_blood_rejected == 12
              && q2px_contact_core_find_target(&core, 3, 1) == NULL, name);
        if (!allowed) {
            check(t.pass == 0 && t.suppress == 12 && t.hidden == 12
                  && st->own_hit_suppressed == 12 && st->own_hit_coalesced == 0
                  && st->own_hit_replayed == 0 && st->resolved_pass == 0,
                  "pellets/cl_own_blood 0: twelve own pellets emit nothing");
        } else {
            check(t.pass == 1 && t.suppress == 11 && t.coalesced == 11
                  && st->own_hit_replayed == 1 && st->own_hit_coalesced == 11
                  && st->own_hit_suppressed == 0 && st->resolved_pass == 1,
                  "pellets/cl_own_blood 1: twelve own pellets are coalesced "
                  "into ONE stock replay");
        }
    }

    /* ---- coalescing never swallows somebody else's fallback ---- */
    for (allowed = 0; allowed < 2; allowed++) {
        q2px_contact_config_t cfg = base_config();
        q2px_contact_actor_t actors[2];
        q2px_contact_te_t foreign = blood_te(Q2PX_CW_MACHINEGUN,
                                             5000.0f, 5000.0f, 0.0f);
        q2px_contact_te_t owned = blood_te(Q2PX_CW_MACHINEGUN,
                                           400.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *df, *dl;
        policy_tally_t t;

        actors[0] = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        actors[1] = actor_at(9, 1, 400.0f, 0.0f, 0.0f);
        foreign.local.resolver_match = false;
        foreign.local.have_start = false;
        owned.local.start[0] = 200.0f;
        cfg.own_blood_allowed = allowed != 0;

        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, actors, 2);
        for (p = 0; p < 6; p++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_SUPERSHOTGUN,
                                            100.0f, 0.0f, 0.0f);
            te.pos[1] = 3.0f * (float)p;
            te.own_blood = true;
            q2px_contact_core_queue_te(&core, &te);
            if (p == 2)
                q2px_contact_core_queue_te(&core, &foreign);
            if (p == 4)
                q2px_contact_core_queue_te(&core, &owned);
        }
        q2px_contact_core_end_message(&core);
        t = tally(&core);
        df = decision_near(&core, 5000.0f);
        dl = decision_near(&core, 400.0f);
        snprintf(name, sizeof(name),
                 "mixed/cl_own_blood %d: the foreign event keeps its one stock "
                 "fallback", allowed);
        check(df && df->policy == Q2PX_CONTACT_PASS_STOCK && !df->own_hit, name);
        snprintf(name, sizeof(name),
                 "mixed/cl_own_blood %d: our own weapon contact is still "
                 "enhanced", allowed);
        check(dl && dl->policy == Q2PX_CONTACT_REPLACE_STOCK
              && dl->record_id != 0, name);
        snprintf(name, sizeof(name),
                 "mixed/cl_own_blood %d: the own pellets are bounded "
                 "independently of the other events", allowed);
        check(allowed ? (t.pass == 2 && t.suppress == 5 && t.coalesced == 5)
                      : (t.pass == 1 && t.suppress == 6 && t.hidden == 6),
              name);
        check(t.replace == 1, "mixed: exactly one enhanced contact");
    }

    /* ---- the one replay is the lighter visual, chosen canonically ---- */
    {
        q2px_contact_config_t cfg = base_config();
        q2px_contact_core_t core_a, core_b;
        q2px_contact_te_t gib = blood_te(Q2PX_CW_SUPERSHOTGUN, 90.0f, 0.0f, 0.0f);
        q2px_contact_te_t b1 = blood_te(Q2PX_CW_SUPERSHOTGUN, 100.0f, 0.0f, 0.0f);
        q2px_contact_te_t b2 = blood_te(Q2PX_CW_SUPERSHOTGUN, 95.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *ra = NULL, *rb = NULL;
        uint32_t i;

        gib.kind = Q2PX_CONTACT_TE_MOREBLOOD;
        gib.own_blood = b1.own_blood = b2.own_blood = true;

        boot(&core_a, &cfg);
        q2px_contact_core_begin_message(&core_a, 1000);
        q2px_contact_core_queue_te(&core_a, &gib);
        q2px_contact_core_queue_te(&core_a, &b1);
        q2px_contact_core_queue_te(&core_a, &b2);
        q2px_contact_core_end_message(&core_a);

        boot(&core_b, &cfg);
        q2px_contact_core_begin_message(&core_b, 1000);
        q2px_contact_core_queue_te(&core_b, &b2);
        q2px_contact_core_queue_te(&core_b, &b1);
        q2px_contact_core_queue_te(&core_b, &gib);
        q2px_contact_core_end_message(&core_b);

        for (i = 0; i < q2px_contact_core_decision_count(&core_a); i++)
            if (q2px_contact_core_decision(&core_a, i)->policy
                == Q2PX_CONTACT_PASS_STOCK)
                ra = q2px_contact_core_decision(&core_a, i);
        for (i = 0; i < q2px_contact_core_decision_count(&core_b); i++)
            if (q2px_contact_core_decision(&core_b, i)->policy
                == Q2PX_CONTACT_PASS_STOCK)
                rb = q2px_contact_core_decision(&core_b, i);

        check(tally(&core_a).pass == 1 && tally(&core_b).pass == 1,
              "replay choice: one replay in either arrival order");
        check(ra && !ra->gib_evidence,
              "replay choice: the lighter TE_BLOOD visual wins over the gib burst");
        check(ra && rb && fabsf(ra->pos[0] - 95.0f) < 0.01f
              && fabsf(rb->pos[0] - 95.0f) < 0.01f,
              "replay choice: the same pellet is replayed whichever order the "
              "pellets arrived in");
    }

    /* ---- prediction-confirmation de-dup with own pellets in the same
     *      message: the confirmed foreign contact commits exactly ONE record,
     *      and the own pellets neither add a record nor steal the replay ---- */
    for (allowed = 0; allowed < 2; allowed++) {
        q2px_contact_config_t cfg = base_config();
        q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
        q2px_predicted_contact_key_t key = make_key();
        q2px_predicted_contact_t pred;
        q2px_contact_te_t confirm = blood_te(Q2PX_CW_RAILGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *dc;
        policy_tally_t t;
        uint32_t predicted_id;

        cfg.own_blood_allowed = allowed != 0;
        boot(&core, &cfg);
        memset(&pred, 0, sizeof(pred));
        pred.key = key;
        pred.flesh = true;
        pred.pos[0] = 100.0f;
        pred.dir[2] = 1.0f;
        pred.have_actor = true;
        pred.actor_entity = 3;
        pred.actor_generation = 1;
        pred.admit_ms = 1000;
        predicted_id = q2px_contact_core_note_predicted(&core, &pred, 1000);
        check(predicted_id != 0, "dedup: the prediction is admitted");

        confirm.have_prediction = true;
        confirm.prediction_key = key;
        confirm.prediction_resolution = Q2PX_PREDICTION_MATCHED_PREDICTED;
        q2px_contact_core_begin_message(&core, 1050);
        q2px_contact_core_set_actors(&core, &a, 1);
        for (p = 0; p < 6; p++) {
            q2px_contact_te_t te = blood_te(Q2PX_CW_SUPERSHOTGUN,
                                            300.0f, 0.0f, 0.0f);
            te.pos[1] = 3.0f * (float)p;
            te.own_blood = true;
            q2px_contact_core_queue_te(&core, &te);
            if (p == 3)
                q2px_contact_core_queue_te(&core, &confirm);
        }
        q2px_contact_core_note_damage_dealt(&core, 40);
        q2px_contact_core_end_message(&core);
        dc = decision_near(&core, 100.0f);
        t = tally(&core);
        snprintf(name, sizeof(name),
                 "dedup/cl_own_blood %d: the confirmation upgrades the SAME "
                 "record in place", allowed);
        check(dc && dc->policy == Q2PX_CONTACT_REPLACE_STOCK
              && dc->record_id == predicted_id && !dc->record_is_new, name);
        snprintf(name, sizeof(name),
                 "dedup/cl_own_blood %d: exactly one committed record, no "
                 "provisional left", allowed);
        check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 1
              && q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_PROVISIONAL) == 0,
              name);
        snprintf(name, sizeof(name),
                 "dedup/cl_own_blood %d: the own pellets are bounded beside it",
                 allowed);
        check(t.replace == 1
              && (allowed ? (t.pass == 1 && t.suppress == 5)
                          : (t.pass == 0 && t.suppress == 6)), name);
    }
}

static void test_deadline_formula(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();

    cfg.effective_rtt_ms = 0;
    cfg.jitter_presentation_ms = 0;
    boot(&core, &cfg);
    check(q2px_contact_core_deadline_ms(&core) == 300,
          "deadline: 250 + 0 + 0 clamps up to the 300 ms floor");

    cfg.effective_rtt_ms = 150;
    cfg.jitter_presentation_ms = 0;
    boot(&core, &cfg);
    check(q2px_contact_core_deadline_ms(&core) == 400,
          "deadline: 250 + 150 + 0 = 400");

    cfg.effective_rtt_ms = 600;
    cfg.jitter_presentation_ms = 40;
    boot(&core, &cfg);
    check(q2px_contact_core_deadline_ms(&core) == 890,
          "deadline: 250 + 600 + 40 = 890");

    cfg.effective_rtt_ms = 5000;
    cfg.jitter_presentation_ms = 5000;
    boot(&core, &cfg);
    check(q2px_contact_core_deadline_ms(&core) == 2000,
          "deadline: the 2000 ms ceiling is enforced");

    /* Existing records retain the deadline captured at admission. */
    {
        q2px_predicted_contact_t pred;
        q2px_contact_config_t slow;
        const q2px_contact_record_t *rec;
        uint32_t id;

        cfg.effective_rtt_ms = 20;
        cfg.jitter_presentation_ms = 0;
        boot(&core, &cfg);
        memset(&pred, 0, sizeof(pred));
        pred.key.connection_generation = 7;
        pred.key.shot_sequence = 5;
        pred.admit_ms = 1000;
        id = q2px_contact_core_note_predicted(&core, &pred, 1000);
        rec = q2px_contact_core_find_record(&core, id);
        check(rec && rec->deadline_ms == 1300u,
              "deadline: the record captures its deadline at admission");
        slow = cfg;
        slow.effective_rtt_ms = 900;
        q2px_contact_core_configure(&core, &slow);
        rec = q2px_contact_core_find_record(&core, id);
        check(rec && rec->deadline_ms == 1300u,
              "deadline: a later Ping Adaptation transition does not move an existing deadline");
        check(q2px_contact_core_deadline_ms(&core) == 1150,
              "deadline: the transition does apply to NEW records");
    }
}

/* ------------------------------------------------------------------ */
/* 12b. Invalid / NaN configuration never reaches a budget             */
/* ------------------------------------------------------------------ */

static void test_invalid_values(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t te = blood_te(Q2PX_CW_SHOTGUN, 100.0f, 0.0f, 0.0f);
    const q2px_contact_target_t *t;
    const float nan_value = 0.0f / 0.0f;

    cfg.corpse_flow = nan_value;
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t != NULL, "invalid: a NaN scale still produces a valid contact");
    check(t && t->reservoir == 0.0f,
          "invalid: a NaN corpse-flow scale falls back to the clamp floor");

    cfg = base_config();
    cfg.weapon_corpse_blood[Q2PX_CW_SHOTGUN] = nan_value;
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->reservoir == 0.0f,
          "invalid: a NaN per-weapon coefficient falls back to the clamp floor");
    check(t && t->strongest_corpse_coeff == 0.0f,
          "invalid: a NaN coefficient never becomes the strongest profile weight");

    /* An out-of-range coefficient is clamped, not trusted. */
    cfg = base_config();
    cfg.weapon_corpse_blood[Q2PX_CW_SHOTGUN] = 1000.0f;
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 1000);
    q2px_contact_core_set_actors(&core, &a, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    t = q2px_contact_core_find_target(&core, 3, 1);
    check(t && t->strongest_corpse_coeff == 4.0f,
          "invalid: an out-of-range coefficient is clamped to the 0..4 range");
}

/* ------------------------------------------------------------------ */
/* 13. Weapon table coverage                                           */
/* ------------------------------------------------------------------ */

static void test_weapon_table(void)
{
    int i, j;
    for (i = 0; i < Q2PX_CW_COUNT; i++) {
        const q2px_contact_weapon_profile_t *p =
            q2px_contact_weapon_profile((q2px_contact_weapon_t)i);
        check(p && p->id && p->id[0], "weapons: every id is present");
        check(p->live_blood >= 0.0f && p->live_blood <= 4.0f,
              "weapons: live blood is inside 0..4");
        check(p->corpse_blood >= 0.0f && p->corpse_blood <= 4.0f,
              "weapons: corpse blood is inside 0..4");
        check(p->decal >= 0.0f && p->decal <= 4.0f,
              "weapons: decal is inside 0..4");
        for (j = 0; j < i; j++)
            check(strcmp(q2px_contact_weapon_profile((q2px_contact_weapon_t)j)->id,
                         p->id) != 0, "weapons: ids are unique");
    }
    check(q2px_contact_weapon_profile((q2px_contact_weapon_t)Q2PX_CW_COUNT)
          == q2px_contact_weapon_profile(Q2PX_CW_GENERIC),
          "weapons: an out-of-range id falls back to generic, never off the table");
    check(q2px_contact_weapon_profile(Q2PX_CW_BFG)->vaporize,
          "weapons: only the BFG vaporizes by Factory default");
    {
        int vapor = 0;
        for (i = 0; i < Q2PX_CW_COUNT; i++)
            if (q2px_contact_weapon_profile((q2px_contact_weapon_t)i)->vaporize)
                vapor++;
        check(vapor == 1, "weapons: exactly one Factory vaporizing profile");
    }
}

/* ------------------------------------------------------------------ */
/* 14. Reset semantics                                                 */
/* ------------------------------------------------------------------ */

static void test_reset(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    q2px_contact_actor_t a = actor_at(3, 1, 100.0f, 0.0f, 0.0f);
    int reason;

    for (reason = 0; reason < Q2PX_CONTACT_RESET_COUNT; reason++) {
        q2px_contact_te_t te = blood_te(Q2PX_CW_SHOTGUN, 100.0f, 0.0f, 0.0f);
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 1,
              "reset: a contact exists before the reset");
        q2px_contact_core_reset(&core, (q2px_contact_reset_reason_t)reason);
        check(q2px_contact_core_record_count(&core, Q2PX_CONTACT_RECORD_COMMITTED) == 0,
              "reset: every reset reason clears the ledger");
        check(q2px_contact_core_find_target(&core, 3, 1) == NULL,
              "reset: every reset reason clears target state");
        check(q2px_contact_core_stats(&core)->resolved_replace == 0,
              "reset: counters restart from zero");
        check(q2px_contact_core_enabled(&core),
              "reset: the published configuration survives an in-frame reset");
    }
}

/* ------------------------------------------------------------------ */
/* 17. Actor material / biology policy (dispatch 2026-08-28 E)         */
/* ------------------------------------------------------------------ */

typedef struct {
    const q2px_contact_decision_t *blood;
    const q2px_contact_decision_t *gib;
    const q2px_contact_target_t *target;
} material_drive_t;

/* One fully attributed TE_BLOOD + TE_MOREBLOOD transaction against ONE actor
 * carrying `mat`, followed by death frames and a tick. */
static material_drive_t material_drive(q2px_contact_core_t *core, int entnum,
                                       const q2px_contact_material_policy_t *mat,
                                       uint32_t now)
{
    material_drive_t d;
    q2px_contact_actor_t a = actor_at(entnum, 1, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t blood = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
    q2px_contact_te_t gib = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 4.0f);

    a.base_player_model = false;
    a.have_death_frames = true;
    a.death_frame_first = 60;
    a.death_frame_last = 72;
    a.frame = 5;
    a.material = *mat;
    gib.kind = Q2PX_CONTACT_TE_MOREBLOOD;

    q2px_contact_core_begin_message(core, now);
    q2px_contact_core_set_actors(core, &a, 1);
    q2px_contact_core_queue_te(core, &blood);
    q2px_contact_core_queue_te(core, &gib);
    q2px_contact_core_note_damage_dealt(core, 40);
    q2px_contact_core_end_message(core);

    d.blood = decision_for_ordinal(core, 0);
    d.gib = decision_for_ordinal(core, 1);
    a.frame = 65;
    q2px_contact_core_observe_actors(core, &a, 1, now + 50);
    q2px_contact_core_tick(core, now + 80);
    d.target = q2px_contact_core_find_target(core, entnum, 1);
    return d;
}

static void test_material_policy(void)
{
    q2px_contact_core_t core;
    q2px_contact_config_t cfg = base_config();
    float organic_reservoir = 0.0f;

    /* The hard veto is a property of the production normalizer. */
    {
        q2px_contact_material_policy_t lying = material_of(
            Q2PX_CONTACT_MATERIAL_MECHANICAL, 1.0f, 1.0f, true, true, true, true);
        q2px_contact_material_policy_t eff = q2px_contact_material_effective(&lying);
        q2px_contact_material_policy_t unk = q2px_contact_material_effective(NULL);
        q2px_contact_material_policy_t bad = material_of(
            (q2px_contact_material_class_t)99, 1.0f, 1.0f, true, true, true, true);
        q2px_contact_material_policy_t badeff = q2px_contact_material_effective(&bad);
        check(eff.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL && eff.blood == 0.0f
              && !eff.wounds && !eff.stains && !eff.reservoir && !eff.release
              && eff.debris == 1.0f,
              "material: MECHANICAL is forced to zero blood whatever the table said");
        check(unk.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN && unk.blood == 1.0f
              && unk.wounds && unk.stains && !unk.reservoir && !unk.release,
              "material: the UNKNOWN fallback is transient only");
        check(badeff.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN && !badeff.reservoir
              && !badeff.release,
              "material: an out-of-range class is UNKNOWN, never biological");
    }

    /* ORGANIC reference. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t org = q2px_contact_material_player();
        material_drive_t d = material_drive(&core, 3, &org, 1000);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_REPLACE_STOCK
              && d.gib && d.gib->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "material: ORGANIC yields the enhanced contact");
        check(d.gib && d.gib->gib_evidence && d.blood && !d.blood->gib_evidence,
              "material: ORGANIC keeps TE_MOREBLOOD gib evidence");
        check(d.blood && d.blood->material.cls == Q2PX_CONTACT_MATERIAL_ORGANIC
              && !d.blood->mechanical_response,
              "material: the decision carries the resolved ORGANIC policy");
        check(d.target && d.target->wound_count == 2 && d.target->reservoir > 0.0f
              && d.target->ev_gib && d.target->death_proven,
              "material: ORGANIC counts wounds, reservoir and gib evidence");
        check(q2px_contact_core_release_count(&core) == 1
              && q2px_contact_core_release(&core, 0)->material.cls
                 == Q2PX_CONTACT_MATERIAL_ORGANIC,
              "material: ORGANIC death releases one corpse carrying its policy");
        organic_reservoir = d.target ? d.target->reservoir : 0.0f;
    }

    /* MECHANICAL: zero on every blood channel, TE_MOREBLOOD included. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t mech = material_of(
            Q2PX_CONTACT_MATERIAL_MECHANICAL, 0.0f, 1.0f, false, false, false, false);
        material_drive_t d = material_drive(&core, 4, &mech, 1000);
        const q2px_contact_stats_t *st = q2px_contact_core_stats(&core);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_VETO_BLOOD
              && d.gib && d.gib->policy == Q2PX_CONTACT_VETO_BLOOD,
              "material: MECHANICAL vetoes TE_BLOOD and TE_MOREBLOOD");
        check(d.gib && !d.gib->gib_evidence && d.blood && !d.blood->vaporize,
              "material: TE_MOREBLOOD cannot override the MECHANICAL veto");
        check(d.blood && d.blood->mechanical_response
              && d.gib && d.gib->mechanical_response,
              "material: a configured debris response fires on a new record");
        check(d.blood && d.blood->material.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL
              && d.blood->material.blood == 0.0f,
              "material: the veto decision carries the MECHANICAL policy");
        check(d.target && d.target->wound_count == 0
              && d.target->reservoir == 0.0f && !d.target->ev_gib,
              "material: MECHANICAL has no wounds, reservoir or gib evidence");
        check(d.target && d.target->death_proven && d.target->released
              && q2px_contact_core_release_count(&core) == 0,
              "material: a proven MECHANICAL death never releases a corpse");
        check(st->material_blood_vetoed == 2 && st->material_gib_vetoed == 1
              && st->material_release_denied == 1 && st->corpse_released == 0,
              "material: MECHANICAL vetoes and denials are counted");
        q2px_contact_core_tick(&core, 1200);
        check(q2px_contact_core_release_count(&core) == 0
              && st->material_release_denied == 1,
              "material: the release denial latches");
    }

    /* MECHANICAL with the blood family OFF is still a veto, never the stock
     * flesh fallback. */
    {
        q2px_contact_config_t off = cfg;
        q2px_contact_material_policy_t mech = material_of(
            Q2PX_CONTACT_MATERIAL_MECHANICAL, 0.0f, 1.0f, false, false, false, false);
        material_drive_t d;
        off.blood = false;
        off.vaporize = false;
        boot(&core, &off);
        d = material_drive(&core, 5, &mech, 1000);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_VETO_BLOOD
              && d.gib && d.gib->policy == Q2PX_CONTACT_VETO_BLOOD,
              "material: MECHANICAL never falls back to the stock flesh replay");
    }

    /* MECHANICAL with debris 0: veto without any response. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t mech = material_of(
            Q2PX_CONTACT_MATERIAL_MECHANICAL, 0.0f, 0.0f, false, false, false, false);
        material_drive_t d = material_drive(&core, 6, &mech, 1000);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_VETO_BLOOD
              && !d.blood->mechanical_response,
              "material: no debris coefficient means no mechanical response");
    }

    /* The mechanical response fires exactly once per ledger record: a
     * confirmation of an already admitted provisional does not repeat it. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t mech = material_of(
            Q2PX_CONTACT_MATERIAL_MECHANICAL, 0.0f, 1.0f, false, false, false, false);
        q2px_contact_actor_t a = actor_at(7, 1, 100.0f, 0.0f, 0.0f);
        q2px_predicted_contact_t ev;
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *d;
        uint32_t id;

        a.base_player_model = false;
        a.material = mech;
        memset(&ev, 0, sizeof(ev));
        ev.key.connection_generation = cfg.connection_generation;
        ev.key.command_number = 10;
        ev.key.shot_sequence = 1;
        ev.key.weapon_group = Q2PX_CW_MACHINEGUN;
        ev.pos[0] = 100.0f;
        ev.flesh = true;
        ev.have_actor = true;
        ev.actor_entity = 7;
        ev.actor_generation = 1;
        id = q2px_contact_core_note_predicted(&core, &ev, 900);
        check(id != 0, "material: the provisional record was admitted");

        te.have_prediction = true;
        te.prediction_key = ev.key;
        te.prediction_resolution = Q2PX_PREDICTION_MATCHED_PREDICTED;
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, &a, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_VETO_BLOOD && !d->record_is_new
              && !d->mechanical_response,
              "material: a confirmation of an existing record never repeats the "
              "mechanical response");
    }

    /* MIXED: explicit coefficient scales the reservoir, wounds by policy. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t mixed = material_of(
            Q2PX_CONTACT_MATERIAL_MIXED, 0.5f, 1.0f, true, true, true, true);
        material_drive_t d = material_drive(&core, 8, &mixed, 1000);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_REPLACE_STOCK
              && d.blood->material.cls == Q2PX_CONTACT_MATERIAL_MIXED
              && d.blood->material.blood == 0.5f && d.blood->material.debris == 1.0f
              && !d.blood->mechanical_response,
              "material: MIXED yields the enhanced contact with both coefficients");
        check(d.gib && d.gib->gib_evidence,
              "material: MIXED keeps gib evidence");
        check_near(d.target ? d.target->reservoir : -1.0f,
                   organic_reservoir * 0.5f, 1e-3f,
                   "material: the MIXED reservoir is the ORGANIC one scaled by blood");
        check(d.target && d.target->wound_count == 2,
              "material: MIXED wounds follow the policy");
        check(q2px_contact_core_release_count(&core) == 1
              && q2px_contact_core_release(&core, 0)->material.cls
                 == Q2PX_CONTACT_MATERIAL_MIXED
              && q2px_contact_core_release(&core, 0)->reservoir
                 == (d.target ? d.target->reservoir : -2.0f),
              "material: MIXED releases its scaled reservoir with its policy");
    }

    /* MIXED without wounds / reservoir / release (e.g. the Icarus pod). */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t pod = material_of(
            Q2PX_CONTACT_MATERIAL_MIXED, 0.25f, 1.0f, false, false, false, false);
        material_drive_t d = material_drive(&core, 9, &pod, 1000);
        const q2px_contact_stats_t *st = q2px_contact_core_stats(&core);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_REPLACE_STOCK
              && d.target && d.target->wound_count == 0
              && d.target->reservoir == 0.0f,
              "material: a MIXED policy without wounds/reservoir counts neither");
        check(d.target && d.target->death_proven
              && q2px_contact_core_release_count(&core) == 0
              && st->material_release_denied == 1
              && st->material_reservoir_denied == 2,
              "material: a MIXED policy without release never pools");
    }

    /* UNKNOWN: zeroed material = transient response, no persistence. */
    boot(&core, &cfg);
    {
        q2px_contact_material_policy_t none;
        material_drive_t d;
        memset(&none, 0, sizeof(none));
        d = material_drive(&core, 10, &none, 1000);
        check(d.blood && d.blood->policy == Q2PX_CONTACT_REPLACE_STOCK
              && d.blood->material.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN
              && d.blood->material.blood == 1.0f,
              "material: UNKNOWN keeps the transient event-family fallback");
        check(d.target && d.target->reservoir == 0.0f && d.target->death_proven
              && q2px_contact_core_release_count(&core) == 0,
              "material: UNKNOWN never creates a corpse reservoir or release");
    }

    /* A decision without an actor carries the UNKNOWN fallback. */
    boot(&core, &cfg);
    {
        q2px_contact_te_t te = blood_te(Q2PX_CW_MACHINEGUN, 100.0f, 0.0f, 0.0f);
        const q2px_contact_decision_t *d;
        q2px_contact_core_begin_message(&core, 1000);
        q2px_contact_core_set_actors(&core, NULL, 0);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_note_damage_dealt(&core, 40);
        q2px_contact_core_end_message(&core);
        d = decision_for_ordinal(&core, 0);
        check(d && d->policy == Q2PX_CONTACT_REPLACE_STOCK
              && d->material.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN
              && !d->material.reservoir && !d->mechanical_response,
              "material: an actor-less contact carries the UNKNOWN fallback");
    }
}

/* ------------------------------------------------------------------ */
/* 18. The shipped material registry                                   */
/* ------------------------------------------------------------------ */

static void test_material_registry(void)
{
    const int count = q2px_contact_material_entry_count();
    int i, organic = 0, mechanical = 0, mixed = 0;
    char buf[Q2PX_CONTACT_MATERIAL_PATH_MAX];
    const q2px_contact_material_entry_t *e;
    q2px_contact_material_policy_t got;
    bool c;

    check(count >= 20, "registry: the audited roster is present");

    for (i = 0; i < count; i++) {
        int j;
        e = q2px_contact_material_entry(i);
        check(e != NULL, "registry: every index resolves");
        if (!e)
            continue;
        /* Keys are stored normalized: lower case, forward slashes. */
        check(q2px_contact_material_normalize(e->path, buf, sizeof(buf)) > 0
              && !strcmp(buf, e->path),
              "registry: every key is stored in normalized form");
        check(e->evidence && e->evidence[0],
              "registry: every entry cites its game-source evidence");
        for (j = 0; j < i; j++)
            check(strcmp(q2px_contact_material_entry(j)->path, e->path) != 0,
                  "registry: no duplicate key");
        switch (e->policy.cls) {
        case Q2PX_CONTACT_MATERIAL_ORGANIC:
            organic++;
            check(e->policy.blood > 0.0f,
                  "registry: ORGANIC carries a blood coefficient");
            break;
        case Q2PX_CONTACT_MATERIAL_MECHANICAL:
            mechanical++;
            check(e->policy.blood == 0.0f && !e->policy.wounds
                  && !e->policy.stains && !e->policy.reservoir
                  && !e->policy.release,
                  "registry: MECHANICAL entries are zero on every blood channel");
            check(e->policy.debris > 0.0f,
                  "registry: MECHANICAL entries carry a bounded debris response");
            break;
        case Q2PX_CONTACT_MATERIAL_MIXED:
            mixed++;
            check(e->policy.blood > 0.0f && e->policy.debris > 0.0f,
                  "registry: MIXED entries carry explicit blood AND debris");
            break;
        default:
            check(0, "registry: an entry must never be UNKNOWN");
            break;
        }
        /* The lookup finds the entry by raw and by mangled path. */
        check(q2px_contact_material_lookup(e->path) == e,
              "registry: exact lookup finds the entry");
    }
    check(organic >= 12 && mechanical >= 2 && mixed >= 5,
          "registry: every audited class is represented");

    /* The explicitly audited models. */
    e = q2px_contact_material_lookup("MODELS\\MONSTERS\\FLYER\\TRIS.MD2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
          "registry: flyer is MECHANICAL (case/slash-insensitive)");
    e = q2px_contact_material_lookup("./models/monsters/float/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
          "registry: floater is MECHANICAL");
    e = q2px_contact_material_lookup("models/monsters/hover/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL
          && e->policy.blood == 0.0f
          && !e->policy.wounds && !e->policy.stains && !e->policy.reservoir
          && !e->policy.release,
          "registry: hover (flying drone) is MECHANICAL - PO 2026-08-28: "
          "flying drones never bleed");
    e = q2px_contact_material_lookup("models/monsters/tank/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MIXED,
          "registry: tank is MIXED");
    e = q2px_contact_material_lookup("models/monsters/boss1/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MIXED,
          "registry: supertank (boss1) is MIXED");
    e = q2px_contact_material_lookup("models/monsters/boss2/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MIXED,
          "registry: boss2 is MIXED");
    e = q2px_contact_material_lookup("models/monsters/boss3/rider/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MIXED,
          "registry: Makron (boss3/rider) is MIXED");
    e = q2px_contact_material_lookup("models/monsters/boss3/jorg/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_MIXED,
          "registry: Jorg (boss3/jorg) is MIXED");
    e = q2px_contact_material_lookup("models/monsters/soldier/tris.md2");
    check(e && e->policy.cls == Q2PX_CONTACT_MATERIAL_ORGANIC,
          "registry: soldier is ORGANIC");
    check(q2px_contact_material_lookup("models/monsters/nothere/tris.md2") == NULL
          && q2px_contact_material_lookup("") == NULL
          && q2px_contact_material_lookup(NULL) == NULL,
          "registry: an unregistered, empty or NULL path is not classified");
    check(q2px_contact_material_lookup("models/monsters/") == NULL,
          "registry: no models/monsters/* prefix heuristic exists");

    /* Normalization never yields a partial key. */
    {
        char tiny[8];
        check(q2px_contact_material_normalize("models/monsters/flyer/tris.md2",
                                              tiny, sizeof(tiny)) == 0
              && tiny[0] == '\0',
              "registry: a path that does not fit is never a partial key");
    }

    /* Classification cache: identity = model + generation + epoch. */
    q2px_contact_material_cache_reset();
    c = q2px_contact_material_classify(700, 11u, 1u, 1u,
            "models/monsters/flyer/tris.md2", false, &got);
    check(!c && got.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
          "cache: the first classification resolves");
    c = q2px_contact_material_classify(700, 11u, 1u, 1u,
            "models/monsters/soldier/tris.md2", false, &got);
    check(c && got.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
          "cache: the same identity is served from the cache");
    c = q2px_contact_material_classify(700, 11u, 2u, 1u,
            "models/monsters/flyer/tris.md2", false, &got);
    check(!c, "cache: a generation change re-resolves");
    c = q2px_contact_material_classify(700, 12u, 2u, 1u,
            "models/monsters/soldier/tris.md2", false, &got);
    check(!c && got.cls == Q2PX_CONTACT_MATERIAL_ORGANIC,
          "cache: a model change re-resolves to the new class");
    c = q2px_contact_material_classify(700, 12u, 2u, 2u,
            "models/monsters/soldier/tris.md2", false, &got);
    check(!c, "cache: a world epoch change re-resolves");
    c = q2px_contact_material_classify(700, 12u, 2u, 2u,
            "models/monsters/soldier/tris.md2", false, &got);
    check(c, "cache: the re-resolved identity is cached again");
    q2px_contact_material_cache_reset();
    c = q2px_contact_material_classify(700, 12u, 2u, 2u,
            "models/monsters/soldier/tris.md2", false, &got);
    check(!c, "cache: a reset drops every entry");
    c = q2px_contact_material_classify(1, 5u, 1u, 1u,
            "models/monsters/flyer/tris.md2", true, &got);
    check(!c && got.cls == Q2PX_CONTACT_MATERIAL_ORGANIC && got.release,
          "cache: a player entity is ORGANIC through the player path");
    c = q2px_contact_material_classify(Q2PX_CONTACT_MATERIAL_CACHE_SLOTS + 5,
            5u, 1u, 1u, "models/monsters/flyer/tris.md2", false, &got);
    check(!c && got.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
          "cache: an out-of-range entity is classified uncached");
    c = q2px_contact_material_classify(701, 0u, 1u, 1u,
            "models/monsters/nothere/tris.md2", false, &got);
    check(!c && got.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN && !got.release,
          "cache: an unregistered model is the UNKNOWN fallback");
    q2px_contact_material_cache_reset();
}

/* ------------------------------------------------------------------ */

static void test_source_modes(void)
{
    q2px_contact_config_t cfg = base_config();
    q2px_contact_core_t core;
    q2px_contact_actor_t actor = actor_at(2, 1, 100, 0, 0);
    q2px_contact_te_t te;
    memset(&te, 0, sizeof(te));
    te.kind = Q2PX_CONTACT_TE_BLOOD;
    te.pos[0] = 100;
    te.dir[0] = -1;
    te.server_confirmed = true;
    for (int mask = 0; mask < 16; mask++) {
        cfg.source_player = (mask & 1) != 0;
        cfg.source_demos = (mask & 2) != 0;
        cfg.source_monsters = (mask & 4) != 0;
        cfg.source_multiplayer = (mask & 8) != 0;
        for (int mode = 0; mode < 3; mode++) {
            cfg.mode = (q2px_contact_mode_t)mode;
            bool remote = mode == Q2PX_CONTACT_DEMO ? cfg.source_demos
                        : mode == Q2PX_CONTACT_LIVE_SP ? cfg.source_monsters
                        : cfg.source_multiplayer;
            bool local = mode == Q2PX_CONTACT_DEMO ? cfg.source_demos
                       : cfg.source_player || (mode == Q2PX_CONTACT_LIVE_MP
                                                && cfg.source_multiplayer);
            check(q2px_contact_source_allowed(&cfg, false) == remote,
                  "sources: foreign policy is independent in every mode");
            check(q2px_contact_source_allowed(&cfg, true) == local,
                  "sources: local/demo policy is independent in every mode");
            boot(&core, &cfg);
            q2px_contact_core_begin_message(&core, 1000);
            q2px_contact_core_set_actors(&core, &actor, 1);
            q2px_contact_core_queue_te(&core, &te);
            q2px_contact_core_end_message(&core);
            const q2px_contact_decision_t *d = q2px_contact_core_decision(&core, 0);
            check(d && (d->policy == Q2PX_CONTACT_REPLACE_STOCK) == remote,
                  "sources: server blood without a local shot obeys its switch");
            check(d && d->weapon == Q2PX_CW_GENERIC,
                  "sources: unknown server weapon stays generic");
        }
    }
    cfg = base_config();
    cfg.source_monsters = true;
    cfg.mode = Q2PX_CONTACT_LIVE_SP;
    for (int weapon = 0; weapon < Q2PX_CW_COUNT; weapon++) {
        te.server_weapon = (q2px_contact_weapon_t)weapon;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 2000);
        q2px_contact_core_set_actors(&core, &actor, 1);
        q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        const q2px_contact_decision_t *d = q2px_contact_core_decision(&core, 0);
        check(d && d->weapon == (q2px_contact_weapon_t)weapon
              && d->policy == Q2PX_CONTACT_REPLACE_STOCK,
              "sources: observed monster/demo weapons use their own profiles");
    }
    te.server_weapon = Q2PX_CW_GENERIC;
    actor.material.cls = Q2PX_CONTACT_MATERIAL_MECHANICAL;
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 2100);
    q2px_contact_core_set_actors(&core, &actor, 1);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_end_message(&core);
    check(q2px_contact_core_decision(&core, 0)->policy == Q2PX_CONTACT_VETO_BLOOD,
          "sources: mechanical actors never gain blood through the new route");

    actor = actor_at(1, 1, 100, 0, 0);
    actor.is_local_player = true;
    te.own_blood = true;
    for (int own = 0; own <= 1; own++) {
        cfg.own_blood_allowed = own != 0;
        boot(&core, &cfg);
        q2px_contact_core_begin_message(&core, 2200);
        q2px_contact_core_set_actors(&core, &actor, 1);
        for (int pellet = 0; pellet < 12; pellet++)
            q2px_contact_core_queue_te(&core, &te);
        q2px_contact_core_end_message(&core);
        int enhanced = 0;
        for (unsigned i = 0; i < q2px_contact_core_decision_count(&core); i++)
            enhanced += q2px_contact_core_decision(&core, i)->policy
                        == Q2PX_CONTACT_REPLACE_STOCK;
        check(enhanced == own,
              "sources: monster hits on the player honor own blood and coalesce");
    }
    te.own_blood = false;
    cfg = base_config();
    cfg.source_multiplayer = true;
    boot(&core, &cfg);
    q2px_contact_core_begin_message(&core, 3000);
    q2px_contact_te_t local_te = te;
    local_te.pos[0] = 200;
    local_te.local.resolver_match = true;
    local_te.local.have_start = true;
    local_te.local.forward[0] = 1;
    local_te.local.weapon = Q2PX_CW_MACHINEGUN;
    q2px_contact_core_queue_te(&core, &local_te);
    q2px_contact_core_queue_te(&core, &te);
    q2px_contact_core_note_damage_dealt(&core, 100);
    q2px_contact_core_end_message(&core);
    check_near(q2px_contact_core_decision(&core, 0)->damage_proxy, 100, 0.01f,
               "sources: foreign blood does not dilute our confirmed damage");
    check_near(q2px_contact_core_decision(&core, 1)->damage_proxy,
               q2px_contact_weapon_profile(Q2PX_CW_GENERIC)->nominal_damage, 0.01f,
               "sources: foreign blood never inherits our damage amount");
}

int main(void)
{
    test_source_modes();
    test_zero_work();
    test_transaction_ordering();
    test_confidence();
    test_own_blood();
    test_multiple_events_and_targets();
    test_pass_through();
    test_bfg_and_augment();
    test_sustained();
    test_death_evidence();
    test_entity_reuse();
    test_lifetime_and_eviction();
    test_reconciliation();
    test_own_hit_matrix();
    test_invalid_values();
    test_deadline_formula();
    test_weapon_table();
    test_reset();
    test_material_policy();
    test_material_registry();

    printf("AVFX CONTACT CORE: %d checks, %d failures\n", checks, failures);
    if (failures) {
        printf("AVFX CONTACT CORE: RED\n");
        return 1;
    }
    printf("AVFX CONTACT CORE: GREEN\n");
    return 0;
}
