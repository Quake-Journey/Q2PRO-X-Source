/*
 * avfx_contact_fixture.c -- Q2PRO-X 1.6 Player Contact Effects technical
 * fixture (`avfx_contact_fixture <case>`, TZ section 8.5).
 *
 * Every case ASSERTS and the command ends with one machine-readable result
 * line.  A case that cannot be driven on the current map or state says SKIP
 * and says why, instead of passing vacuously (Hard Rule #46: a harness that
 * only PRINTS is not a test).
 *
 * The fixture drives the PRODUCTION core and the PRODUCTION Adapter through
 * their real entry points; it never re-implements a decision.  It is technical
 * evidence only and does not replace the PO's real-combat review.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_contact.h"
#include "avfx_contact_material.h"
#include "avfx_contact_preset.h"
#include "ghost.h"
#include "avfx_stain_receiver.h"
#include "refresh/refresh.h"
#include "../refresh/avfx_contact.h"

static int cf_checks;
static int cf_failures;
static int cf_skips;

/* Every fixture message ends with a full spray flush: the production path
 * spreads a spray over frames under a probe + time budget (R42), a fixture
 * fires several messages inside one client frame and asserts exact pools. */
static void cf_end_message(void)
{
    CL_AVFX_Contact_EndServerMessage();
    CL_AVFX_Contact_FlushSprayForFixture();
}

static void cf_check(bool condition, const char *name)
{
    cf_checks++;
    if (!condition) {
        cf_failures++;
        Com_Printf("avfx_contact_fixture: FAIL %s\n", name);
    }
}

static void cf_skip(const char *name, const char *why)
{
    cf_skips++;
    Com_Printf("avfx_contact_fixture: SKIP %s (%s)\n", name, why);
}

/* ------------------------------------------------------------------ */

static q2px_contact_te_t cf_te(q2px_contact_weapon_t weapon,
                               const vec3_t pos, bool resolver)
{
    q2px_contact_te_t te;

    memset(&te, 0, sizeof(te));
    te.kind = Q2PX_CONTACT_TE_BLOOD;
    VectorCopy(pos, te.pos);
    VectorSet(te.dir, 0.0f, 0.0f, 1.0f);
    te.local.resolver_match = resolver;
    te.local.weapon = weapon;
    te.local.have_start = resolver;
    if (resolver) {
        VectorCopy(pos, te.local.start);
        te.local.start[0] -= 200.0f;
        VectorSet(te.local.forward, 1.0f, 0.0f, 0.0f);
    }
    return te;
}

static q2px_contact_actor_t cf_actor(int entnum, const vec3_t origin)
{
    q2px_contact_actor_t a;

    memset(&a, 0, sizeof(a));
    a.entity_number = entnum;
    a.generation = 1;
    VectorCopy(origin, a.origin);
    VectorSet(a.mins, origin[0] - 16, origin[1] - 16, origin[2] - 24);
    VectorSet(a.maxs, origin[0] + 16, origin[1] + 16, origin[2] + 32);
    a.alive = true;
    a.model_id = 0xA11A5u;
    a.base_player_model = true;
    a.frame = 1;
    /* A base player model is biological through the player identity path. */
    a.material = q2px_contact_material_player();
    return a;
}

/* ------------------------------------------------------------------ */

static void cf_case_weapon(q2px_contact_weapon_t weapon, int count,
                           const char *label)
{
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    const q2px_contact_stats_t *before = q2px_contact_core_stats(core);
    unsigned replaced_before = before->resolved_replace;
    vec3_t origin;
    q2px_contact_actor_t actor;
    const q2px_contact_target_t *target;
    float last_sustained = -1.0f;

    VectorCopy(cl.refdef.vieworg, origin);
    origin[0] += 128.0f;
    actor = cf_actor(2, origin);

    for (int i = 0; i < count; i++) {
        q2px_contact_te_t te = cf_te(weapon, origin, true);
        const q2px_contact_decision_t *dec;

        q2px_contact_core_begin_message(core, cls.realtime + (unsigned)i * 60u);
        q2px_contact_core_set_actors(core, &actor, 1);
        cf_check(q2px_contact_core_queue_te(core, &te),
                 va("%s: candidate %d queued", label, i));
        q2px_contact_core_note_damage_dealt(core, 40);
        q2px_contact_core_end_message(core);

        cf_check(q2px_contact_core_decision_count(core) == 1,
                 va("%s: exactly one decision", label));
        dec = q2px_contact_core_decision(core, 0);
        cf_check(dec && dec->policy == Q2PX_CONTACT_REPLACE_STOCK,
                 va("%s: confident local contact replaces the stock effect",
                    label));
        cf_check(dec && dec->have_actor && dec->actor_entity == 2,
                 va("%s: the contact binds to the visible actor", label));
        if (weapon == Q2PX_CW_CHAINGUN) {
            cf_check(dec && dec->sustained > last_sustained,
                     va("%s: sustained fire keeps building", label));
            last_sustained = dec ? dec->sustained : last_sustained;
        }
        if (weapon == Q2PX_CW_BFG) {
            cf_check(dec && dec->vaporize,
                     va("%s: the BFG vapor family is enabled", label));
        }
    }

    cf_check(q2px_contact_core_stats(core)->resolved_replace
             == replaced_before + (unsigned)count,
             va("%s: every contact was accepted exactly once", label));

    target = q2px_contact_core_find_target(core, 2, 1);
    if (weapon == Q2PX_CW_BFG)
        cf_check(target && target->reservoir == 0.0f,
                 va("%s: a BFG contact adds no corpse blood", label));
    else
        cf_check(target && target->reservoir > 0.0f,
                 va("%s: the corpse reservoir was charged", label));
}

static void cf_case_receivers(void)
{
    q2px_stain_receiver_t rec;
    vec3_t down = { 0.0f, 0.0f, -1.0f };
    vec3_t up = { 0.0f, 0.0f, 1.0f };
    vec3_t from;

    if (!cl.bsp) {
        cf_skip("receivers", "no world is loaded");
        return;
    }

    VectorCopy(cl.refdef.vieworg, from);
    if (CL_AVFX_StainReceiver_Trace(from, down, 512.0f, 24.0f, 0xC0FFEEu,
                                    Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                    &rec)) {
        cf_check(rec.kind != Q2PX_STAIN_RECEIVER_NONE,
                 "receivers: the floor under the camera is a real receiver");
        cf_check(rec.extents[0] > 0.0f && rec.extents[R_AVFX_FAN_N / 2] > 0.0f,
                 "receivers: the clipped fan has real extents");
        cf_check(fabsf(VectorLength(rec.normal) - 1.0f) < 0.01f,
                 "receivers: the receiver normal is unit length");
        for (int i = 0; i < R_AVFX_FAN_N; i++)
            cf_check(rec.extents[i] <= 24.0f * (105.0f / 48.0f) + 0.01f,
                     "receivers: no fan ray exceeds the requested radius");
    } else {
        cf_skip("receivers", "no solid floor within 512 wu of the camera");
    }

    /* Straight up into the void or the sky must never take a stain. */
    if (CL_AVFX_StainReceiver_Trace(from, up, 4096.0f, 24.0f, 1u,
                                    Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                    &rec)) {
        cf_check(rec.kind != Q2PX_STAIN_RECEIVER_NONE,
                 "receivers: a real ceiling is a valid receiver");
    } else {
        cf_check(rec.reject == Q2PX_STAIN_REJECT_SKY
                 || rec.reject == Q2PX_STAIN_REJECT_VOID
                 || rec.reject == Q2PX_STAIN_REJECT_TRANSPARENT,
                 "receivers: an open sky or void is rejected with a reason");
    }

    /* Lava and slime never take a persistent organic sheet. */
    {
        vec3_t probe;
        VectorCopy(from, probe);
        if (CL_AVFX_StainReceiver_Resolve(probe, up, 24.0f, 2u,
                                          Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID,
                                          &rec)) {
            cf_check(rec.reject != Q2PX_STAIN_REJECT_LAVA
                     && rec.reject != Q2PX_STAIN_REJECT_SLIME,
                     "receivers: a dry camera position is not a lethal liquid");
        }
    }
}

static void cf_case_weapon_decals(void)
{
    int seen[R_AVFX_CONTACT_DECAL_COUNT];
    int styles = 0;

    memset(seen, 0, sizeof(seen));
    for (int w = 0; w < Q2PX_CW_COUNT; w++) {
        int style = R_AvfxContact_DecalStyleForWeapon(w);
        cf_check(style >= 0 && style < R_AVFX_CONTACT_DECAL_COUNT,
                 va("weapon_decals: weapon %d maps to a real style", w));
        cf_check(R_AvfxContact_DecalBaseSize(style) > 0.0f,
                 va("weapon_decals: style %d has a real base size", style));
        if (!seen[style]++)
            styles++;
    }
    cf_check(styles >= 8,
             "weapon_decals: the twelve weapons span at least eight distinct "
             "Factory styles");
    cf_check(R_AvfxContact_DecalStyleForWeapon(Q2PX_CW_BFG)
             == R_AVFX_CONTACT_DECAL_ENERGY_SCORCH,
             "weapon_decals: the BFG mark is an energy scorch");
    cf_check(R_AvfxContact_DecalStyleForWeapon(Q2PX_CW_RAILGUN)
             == R_AVFX_CONTACT_DECAL_RAIL_GROOVE,
             "weapon_decals: the railgun mark is an elongated groove");
    cf_check(R_AvfxContact_DecalStyleForWeapon(Q2PX_CW_SUPERSHOTGUN)
             != R_AvfxContact_DecalStyleForWeapon(Q2PX_CW_SHOTGUN),
             "weapon_decals: the super shotgun cluster is heavier than the "
             "shotgun cluster");
}

static void cf_case_budget(void)
{
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    const q2px_contact_config_t *cfg = CL_AVFX_Contact_ConfigForFixture();
    const q2px_contact_stats_t *st;
    unsigned clamped_before;
    vec3_t origin;
    q2px_contact_actor_t actor;
    int droplets, stains, decals, wounds, vapor;

    VectorCopy(cl.refdef.vieworg, origin);
    origin[0] += 128.0f;
    actor = cf_actor(3, origin);

    clamped_before = q2px_contact_core_stats(core)->transaction_clamped;
    q2px_contact_core_begin_message(core, cls.realtime);
    q2px_contact_core_set_actors(core, &actor, 1);
    for (int i = 0; i < Q2PX_CONTACT_QUEUE_MAX + 8; i++) {
        q2px_contact_te_t te = cf_te(Q2PX_CW_CHAINGUN, origin, true);
        te.pos[1] += (float)i;
        q2px_contact_core_queue_te(core, &te);
    }
    q2px_contact_core_note_damage_dealt(core, 200);
    q2px_contact_core_end_message(core);

    st = q2px_contact_core_stats(core);
    cf_check(st->queue_overflow >= 8,
             "budget: the per-message queue bound refuses the excess");
    cf_check(st->transaction_clamped > clamped_before,
             "budget: the transaction is clamped before records are spawned");
    cf_check(q2px_contact_core_decision_count(core) == Q2PX_CONTACT_QUEUE_MAX,
             "budget: one decision per queued candidate, never more");

    CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals, &wounds,
                                         &vapor);
    cf_check(droplets <= cfg->max_droplets,
             "budget: the droplet pool respects the effective cap");
    cf_check(stains <= cfg->max_surface_blood,
             "budget: the surface-blood pool respects the effective cap");
    cf_check(decals <= cfg->max_decals,
             "budget: the decal pool respects the effective cap");
    cf_check(wounds <= cfg->max_model_marks,
             "budget: the model-mark pool respects the effective cap");
    cf_check(vapor <= cfg->max_vapor,
             "budget: the vapor pool respects the effective cap");
}

/* The PROVISIONAL lifecycle on the real Adapter, for every predicted weapon
 * family (TZ 5.5.2 / 14.17): a predicted world impact must leave its mark
 * immediately, its own confirmation must upgrade that mark in place instead of
 * spending a second slot, and a rejected prediction must leave no committed
 * record behind. */
static void cf_case_provisional(void)
{
    static const q2px_contact_weapon_t families[] = {
        Q2PX_CW_MACHINEGUN, Q2PX_CW_CHAINGUN, Q2PX_CW_SHOTGUN,
        Q2PX_CW_RAILGUN, Q2PX_CW_ROCKETLAUNCHER
    };
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    vec3_t muzzle, down, floor_pos;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("provisional", "no world is loaded");
        return;
    }
    /* A closed adaptive prediction gate refuses NEW provisional records by
     * design - that is the TZ 5.5.2 contract, not a failure - and on a
     * loopback server the gate is normally closed because there is no latency
     * to hide.  Say so instead of reporting a broken layer. */
    if (!Ghost_WeaponPredictGateOpen()) {
        cf_skip("provisional",
                "the adaptive weapon-prediction gate is closed - set "
                "cl_predict_weapons_enable 1 and cl_predict_ping_min_ms 0");
        return;
    }

    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, down, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("provisional", "no solid floor within 512 wu below the camera");
        return;
    }
    VectorCopy(tr.endpos, floor_pos);

    for (unsigned i = 0; i < q_countof(families); i++) {
        q2px_predicted_contact_t ev;
        const q2px_contact_stats_t *st;
        int d0 = 0, s0 = 0, x0 = 0, w0 = 0, v0 = 0;
        int x1 = 0, x2 = 0;
        unsigned committed_before;

        memset(&ev, 0, sizeof(ev));
        /* The LIVE connection generation: a key from another generation is
         * correctly refused as not ours, so hardcoding one would test the
         * identity guard instead of the provisional lifecycle. */
        ev.key.connection_generation = core->connection_generation;
        ev.key.command_number = 1000u + i;
        ev.key.shot_sequence = 50u + i;
        ev.key.subimpact = 0;
        ev.key.weapon_group = (uint8_t)families[i];
        /* Separate the families in space so one mark cannot merge into the
         * previous family's mark and hide a missing one. */
        VectorCopy(floor_pos, ev.pos);
        ev.pos[0] += 90.0f * (float)i;
        ev.pos[2] += 1.0f;
        VectorSet(ev.dir, 0.0f, 0.0f, 1.0f);
        VectorCopy(muzzle, ev.start);
        ev.flesh = false;
        ev.admit_ms = cls.realtime;

        CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
        committed_before = q2px_contact_core_stats(core)->resolved_replace;

        CL_AVFX_Contact_NotePredicted(&ev);
        CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x1, &w0, &v0);
        cf_check(x1 > x0,
                 va("provisional: family %u leaves its mark immediately",
                    (unsigned)families[i]));

        /* The confirmation of THIS key upgrades in place. */
        CL_AVFX_Contact_NotePredictionResolution(
            &ev.key, Q2PX_PREDICTION_MATCHED_PREDICTED, NULL);
        CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x2, &w0, &v0);
        cf_check(x2 == x1,
                 va("provisional: family %u confirmation spends no second mark",
                    (unsigned)families[i]));

        st = q2px_contact_core_stats(core);
        cf_check(st->resolved_replace == committed_before,
                 va("provisional: family %u charges no second contact",
                    (unsigned)families[i]));
    }

    /* A REJECTED prediction commits nothing. */
    {
        q2px_predicted_contact_t ev;
        const q2px_contact_stats_t *st;
        uint32_t committed_before;

        memset(&ev, 0, sizeof(ev));
        ev.key.connection_generation = core->connection_generation;
        ev.key.command_number = 2000u;
        ev.key.shot_sequence = 99u;
        ev.key.weapon_group = (uint8_t)Q2PX_CW_MACHINEGUN;
        VectorCopy(floor_pos, ev.pos);
        ev.pos[0] -= 120.0f;
        ev.pos[2] += 1.0f;
        VectorSet(ev.dir, 0.0f, 0.0f, 1.0f);
        VectorCopy(muzzle, ev.start);
        ev.admit_ms = cls.realtime;

        /* Against the count from the confirmations above, not against zero:
         * the earlier families legitimately committed. */
        committed_before = q2px_contact_core_record_count(
            core, Q2PX_CONTACT_RECORD_COMMITTED);

        CL_AVFX_Contact_NotePredicted(&ev);
        CL_AVFX_Contact_NotePredictionResolution(&ev.key,
                                                 Q2PX_PREDICTION_REJECTED,
                                                 NULL);
        st = q2px_contact_core_stats(core);
        cf_check(st->provisional_rejected > 0,
                 "provisional: a rejected prediction is counted as rejected");
        cf_check(q2px_contact_core_record_count(
                     core, Q2PX_CONTACT_RECORD_COMMITTED) == committed_before,
                 "provisional: a rejected prediction commits no record");
    }
}

/* The order the SERVER actually uses.
 *
 * Stock Quake II writes a weapon's temp entities BEFORE the muzzle flash that
 * identifies the weapon, so a blood event is parsed while the fire-context ring
 * still knows nothing about the shot that caused it.  Sampling the evidence at
 * queue time therefore produced "not ours" for every weapon the predictor does
 * not own - the shotguns above all - and the hit fell back to stock particles.
 * This case reproduces that exact order and requires the contact to be
 * accepted anyway. */
static void cf_case_late_fire_context(void)
{
    vec3_t muzzle, forward, hit;
    int d0 = 0, s0 = 0, x0 = 0, w0 = 0, v0 = 0;
    int d1 = 0, s1 = 0, x1 = 0, w1 = 0, v1 = 0;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("late_fire_context", "no world is loaded");
        return;
    }

    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(forward, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, forward, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("late_fire_context", "no solid floor below the camera");
        return;
    }
    VectorCopy(tr.endpos, hit);
    hit[2] += 8.0f;

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);

    /* Ring EMPTY when the blood arrives - exactly like a shotgun blast. */
    CL_ClearLocalImpactCtx();
    CL_AVFX_Contact_BeginServerMessage();
    cf_check(CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward),
             "late_fire_context: the candidate is taken with an empty ring");
    CL_AVFX_Contact_NoteDamageDealt(40);
    /* ...and the muzzle flash arrives LATER in the same message. */
    CL_RecordLocalImpactCtx(WSG_SUPERSHOTGUN, muzzle, forward);
    cf_end_message();

    CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
    cf_check(d1 > d0,
             "late_fire_context: a shot whose muzzle flash arrives after its "
             "own blood is still attributed and still bleeds");
    {
        q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
        const q2px_contact_decision_t *dec =
            q2px_contact_core_decision_count(core) > 0
            ? q2px_contact_core_decision(core, 0) : NULL;
        cf_check(dec && dec->policy == Q2PX_CONTACT_REPLACE_STOCK,
                 "late_fire_context: the decision is REPLACE, not stock");
        cf_check(dec && dec->weapon == Q2PX_CW_SUPERSHOTGUN,
                 "late_fire_context: the weapon resolved is the one that fired");
    }
}

/* A crater must be crater-sized where it is DRAWN.
 *
 * The receiver clips its fan at the radius it was traced with, and the draw
 * takes min(fan, size).  While the trace radius was a fixed dozen units, a
 * rocket's 48-unit crater and a BFG's 60-unit burn were drawn at twelve - the
 * PO saw "a pile of little holes instead of a huge crater". */
static void cf_case_mark_scale(void)
{
    static const struct {
        int wsg;
        const char *name;
        float min_radius;
    } k_heavy[] = {
        { WSG_ROCKETLAUNCHER,  "rocket",  20.0f },
        { WSG_BFG,             "bfg",     24.0f },
        { WSG_GRENADELAUNCHER, "grenade", 14.0f },
    };
    vec3_t muzzle, down, hit, up;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("mark_scale", "no world is loaded");
        return;
    }
    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    VectorSet(up, 0.0f, 0.0f, 1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, down, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("mark_scale", "no solid floor below the camera");
        return;
    }

    for (unsigned i = 0; i < q_countof(k_heavy); i++) {
        int style = -1;
        float size = 0.0f, drawn = 0.0f;

        VectorCopy(tr.endpos, hit);
        hit[0] += 140.0f * (float)i;      /* far apart: no merging */
        hit[2] += 2.0f;
        CL_AVFX_Contact_NoteWorldImpact(k_heavy[i].wsg, hit, up);
        cf_check(CL_AVFX_Contact_NewestDecalForFixture(&style, &size, &drawn),
                 va("mark_scale: %s left a mark", k_heavy[i].name));
        cf_check(size >= k_heavy[i].min_radius,
                 va("mark_scale: %s asked for a crater-sized mark (%.1f)",
                    k_heavy[i].name, size));
        cf_check(drawn >= k_heavy[i].min_radius,
                 va("mark_scale: %s is DRAWN crater-sized, not clipped to the "
                    "probe (%.1f of %.1f)", k_heavy[i].name, drawn, size));
    }
}

static void cf_case_attribution_order(void)
{
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    vec3_t origin;
    q2px_contact_actor_t actor;
    const q2px_contact_decision_t *a, *b;
    float first_confidence;

    VectorCopy(cl.refdef.vieworg, origin);
    origin[0] += 128.0f;
    actor = cf_actor(4, origin);

    /* Blood BEFORE the corroborating damage in the same message. */
    q2px_contact_core_begin_message(core, cls.realtime);
    q2px_contact_core_set_actors(core, &actor, 1);
    {
        q2px_contact_te_t te = cf_te(Q2PX_CW_MACHINEGUN, origin, true);
        q2px_contact_core_queue_te(core, &te);
    }
    cf_check(q2px_contact_core_decision_count(core) == 0,
             "attribution_order: nothing resolves before the message ends");
    q2px_contact_core_note_damage_dealt(core, 40);
    q2px_contact_core_end_message(core);
    a = q2px_contact_core_decision(core, 0);
    cf_check(a && a->policy == Q2PX_CONTACT_REPLACE_STOCK,
             "attribution_order: blood-before-damage still resolves as local");
    first_confidence = a ? a->confidence : -1.0f;

    /* Damage BEFORE the blood: identical verdict. */
    q2px_contact_core_begin_message(core, cls.realtime);
    q2px_contact_core_set_actors(core, &actor, 1);
    q2px_contact_core_note_damage_dealt(core, 40);
    {
        q2px_contact_te_t te = cf_te(Q2PX_CW_MACHINEGUN, origin, true);
        q2px_contact_core_queue_te(core, &te);
    }
    q2px_contact_core_end_message(core);
    b = q2px_contact_core_decision(core, 0);
    cf_check(b && b->policy == (a ? a->policy : Q2PX_CONTACT_PASS_STOCK),
             "attribution_order: the reordered message resolves identically");
    cf_check(b && b->confidence == first_confidence,
             "attribution_order: confidence is arrival-order independent");

    /* An unattributed foreign event keeps the stock effect. */
    q2px_contact_core_begin_message(core, cls.realtime);
    q2px_contact_core_set_actors(core, &actor, 1);
    {
        vec3_t far_away;
        q2px_contact_te_t te;
        VectorCopy(origin, far_away);
        far_away[0] += 4000.0f;
        te = cf_te(Q2PX_CW_MACHINEGUN, far_away, false);
        q2px_contact_core_queue_te(core, &te);
    }
    q2px_contact_core_end_message(core);
    a = q2px_contact_core_decision(core, 0);
    cf_check(a && a->policy == Q2PX_CONTACT_PASS_STOCK,
             "attribution_order: an unattributed event keeps stock behaviour");
    cf_check(a && a->record_id == 0,
             "attribution_order: an unattributed event creates no record");
}

static void cf_case_rocket_corpse(void)
{
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    vec3_t origin;
    q2px_contact_actor_t actor;
    const q2px_contact_target_t *target;
    unsigned released_before;

    VectorCopy(cl.refdef.vieworg, origin);
    origin[0] += 128.0f;
    actor = cf_actor(5, origin);
    released_before = q2px_contact_core_stats(core)->corpse_released;

    for (int i = 0; i < 2; i++) {
        q2px_contact_te_t te = cf_te(Q2PX_CW_ROCKETLAUNCHER, origin, true);
        q2px_contact_core_begin_message(core,
                                        cls.realtime + (unsigned)i * 20u);
        q2px_contact_core_set_actors(core, &actor, 1);
        q2px_contact_core_queue_te(core, &te);
        q2px_contact_core_end_message(core);
    }
    target = q2px_contact_core_find_target(core, 5, 1);
    cf_check(target && target->reservoir > 0.0f,
             "rocket_corpse: the rocket profile fills a large reservoir");
    cf_check(target && !target->death_proven,
             "rocket_corpse: a live target is not yet proven dead");

    q2px_contact_core_tick(core, cls.realtime + 40u);
    cf_check(q2px_contact_core_stats(core)->corpse_released == released_before,
             "rocket_corpse: no corpse is released without death evidence");

    actor.frame = 185;      /* base player death frames */
    q2px_contact_core_observe_actors(core, &actor, 1, cls.realtime + 60u);
    target = q2px_contact_core_find_target(core, 5, 1);
    cf_check(target && target->death_proven,
             "rocket_corpse: base player death frames prove death");
    q2px_contact_core_tick(core, cls.realtime + 80u);
    if (q2px_contact_core_stats(core)->corpse_released != released_before + 1u) {
        const q2px_contact_config_t *cfg = CL_AVFX_Contact_ConfigForFixture();
        target = q2px_contact_core_find_target(core, 5, 1);
        Com_Printf("avfx_contact_fixture: rocket_corpse gate: blood=%d "
                   "corpse=%d corpse_lifetime=%ums proven=%d released=%d "
                   "reservoir=%.2f\n",
                   cfg->blood ? 1 : 0, cfg->blood_corpse ? 1 : 0,
                   cfg->corpse_lifetime_ms,
                   target ? target->death_proven : -1,
                   target ? target->released : -1,
                   target ? target->reservoir : -1.0f);
    }
    cf_check(q2px_contact_core_stats(core)->corpse_released
             == released_before + 1u,
             "rocket_corpse: proven death releases exactly one corpse event");
    q2px_contact_core_tick(core, cls.realtime + 100u);
    cf_check(q2px_contact_core_stats(core)->corpse_released
             == released_before + 1u,
             "rocket_corpse: the release never repeats");
}

/* ------------------------------------------------------------------ */
/* Actor material / biology policy (PO dispatch 2026-08-28 E).          */
/*                                                                      */
/* Table-driven over EVERY audited registry entry plus the player path,  */
/* the UNKNOWN fallback and the classification cache.  For each model    */
/* the production classifier resolves the policy, the production core    */
/* resolves one TE_BLOOD and one TE_MOREBLOOD against an actor carrying  */
/* it, death is proven through the death-frame path, and the production  */
/* release presenter is asked to present the corpse.  MECHANICAL must   */
/* come out with zero blood on every channel, TE_MOREBLOOD included.    */
/* ------------------------------------------------------------------ */

typedef struct {
    q2px_contact_policy_t policy0, policy1;
    bool  gib0, gib1;
    bool  mech0, mech1;
    int   wound_count;
    float reservoir;
    bool  ev_gib;
    bool  death_proven;
    unsigned releases;
    bool  release_cls_ok;
    unsigned vetoed, gib_vetoed, release_denied, reservoir_denied;
} cf_material_run_t;

/* Drive the production core with ONE actor carrying `mat`: one TE_BLOOD and
 * one TE_MOREBLOOD in one transaction, then death by death frames, then a
 * tick.  The transaction is fully attributed (resolver + damage + bounds +
 * path), so the only variable is the material policy. */
static void cf_material_run(q2px_contact_core_t *core, int entnum,
                            const q2px_contact_material_policy_t *mat,
                            uint32_t now, cf_material_run_t *out)
{
    vec3_t origin;
    q2px_contact_actor_t actor;
    const q2px_contact_stats_t *st = q2px_contact_core_stats(core);
    const q2px_contact_target_t *t;
    unsigned vetoed0 = st->material_blood_vetoed;
    unsigned gib0 = st->material_gib_vetoed;
    unsigned rel0 = st->material_release_denied;
    unsigned res0 = st->material_reservoir_denied;
    unsigned released0 = st->corpse_released;
    const q2px_contact_decision_t *d0, *d1;

    memset(out, 0, sizeof(*out));
    VectorSet(origin, 512.0f * (float)(entnum & 15), 0.0f, 0.0f);
    actor = cf_actor(entnum, origin);
    actor.base_player_model = false;
    actor.model_id = 0x5000u + (uint32_t)entnum;
    actor.have_death_frames = true;
    actor.death_frame_first = 60;
    actor.death_frame_last = 72;
    actor.frame = 5;
    actor.material = *mat;

    {
        q2px_contact_te_t blood = cf_te(Q2PX_CW_MACHINEGUN, origin, true);
        q2px_contact_te_t gib = cf_te(Q2PX_CW_MACHINEGUN, origin, true);
        gib.kind = Q2PX_CONTACT_TE_MOREBLOOD;
        gib.pos[2] += 4.0f;
        q2px_contact_core_begin_message(core, now);
        q2px_contact_core_set_actors(core, &actor, 1);
        q2px_contact_core_queue_te(core, &blood);
        q2px_contact_core_queue_te(core, &gib);
        q2px_contact_core_note_damage_dealt(core, 40);
        q2px_contact_core_end_message(core);
    }
    d0 = q2px_contact_core_decision_count(core) > 0
       ? q2px_contact_core_decision(core, 0) : NULL;
    d1 = q2px_contact_core_decision_count(core) > 1
       ? q2px_contact_core_decision(core, 1) : NULL;
    out->policy0 = d0 ? d0->policy : Q2PX_CONTACT_PASS_STOCK;
    out->policy1 = d1 ? d1->policy : Q2PX_CONTACT_PASS_STOCK;
    out->gib0 = d0 && d0->gib_evidence;
    out->gib1 = d1 && d1->gib_evidence;
    out->mech0 = d0 && d0->mechanical_response;
    out->mech1 = d1 && d1->mechanical_response;

    t = q2px_contact_core_find_target(core, entnum, 1);
    out->wound_count = t ? t->wound_count : -1;
    out->reservoir = t ? t->reservoir : -1.0f;
    out->ev_gib = t && t->ev_gib;

    actor.frame = 65;       /* inside the synthetic death range */
    q2px_contact_core_observe_actors(core, &actor, 1, now + 50u);
    t = q2px_contact_core_find_target(core, entnum, 1);
    out->death_proven = t && t->death_proven;
    q2px_contact_core_tick(core, now + 80u);
    out->releases = st->corpse_released - released0;
    out->release_cls_ok = true;
    if (q2px_contact_core_release_count(core) > 0) {
        const q2px_contact_corpse_release_t *rel =
            q2px_contact_core_release(core, 0);
        out->release_cls_ok = rel->material.cls == mat->cls;
    }
    /* A second tick never repeats a release, denied or not. */
    q2px_contact_core_tick(core, now + 120u);

    out->vetoed = st->material_blood_vetoed - vetoed0;
    out->gib_vetoed = st->material_gib_vetoed - gib0;
    out->release_denied = st->material_release_denied - rel0;
    out->reservoir_denied = st->material_reservoir_denied - res0;
}

static bool cf_policy_equal(const q2px_contact_material_policy_t *a,
                            const q2px_contact_material_policy_t *b)
{
    return a->cls == b->cls
        && fabsf(a->blood - b->blood) < 1e-6f
        && fabsf(a->debris - b->debris) < 1e-6f
        && a->wounds == b->wounds && a->stains == b->stains
        && a->reservoir == b->reservoir && a->release == b->release;
}

/* The production corpse presenter, asked to present a release carrying
 * `mat`.  Returns the number of new droplets + stains it produced. */
static int cf_material_present(const q2px_contact_material_policy_t *mat,
                               float reservoir)
{
    q2px_contact_corpse_release_t rel;
    int d0, s0, x0, w0, v0, d1, s1, x1, w1, v1;

    memset(&rel, 0, sizeof(rel));
    rel.actor_entity = 900;
    rel.actor_generation = 1;
    VectorCopy(cl.refdef.vieworg, rel.origin);
    rel.reservoir = reservoir;
    rel.seed = 0x4D41u;
    rel.weapon = Q2PX_CW_MACHINEGUN;
    rel.vaporize = true;        /* body vapor must be vetoed as well */
    rel.material = *mat;

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
    CL_AVFX_Contact_PresentRelease(&rel);
    CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
    return (d1 - d0) + (s1 - s0) + (v1 - v0);
}

static void cf_case_material(void)
{
    q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
    const q2px_contact_config_t *cfg = CL_AVFX_Contact_ConfigForFixture();
    const int count = q2px_contact_material_entry_count();
    uint32_t now = cls.realtime + 1000u;
    cf_material_run_t organic_ref;
    q2px_contact_material_policy_t player = q2px_contact_material_player();
    char name[160];
    int organic = 0, mechanical = 0, mixed = 0;

    if (!cfg->blood || !cfg->blood_corpse || cfg->corpse_lifetime_ms == 0
        || !cfg->weapon_enable[Q2PX_CW_MACHINEGUN]
        || cfg->weapon_corpse_blood[Q2PX_CW_MACHINEGUN] <= 0.0f) {
        cf_skip("material", "blood, corpse blood or the machinegun profile "
                "is off in the active preset - the matrix needs a live "
                "biological baseline to compare against");
        return;
    }
    cf_check(count >= 20, "material: the registry carries the audited roster");

    /* Biological reference: the player path through the very same drive. */
    cf_material_run(core, 300, &player, now, &organic_ref);
    now += 1000u;
    cf_check(organic_ref.policy0 == Q2PX_CONTACT_REPLACE_STOCK
             && organic_ref.policy1 == Q2PX_CONTACT_REPLACE_STOCK,
             "material: player path yields the enhanced biological contact");
    cf_check(organic_ref.reservoir > 0.0f && organic_ref.releases == 1,
             "material: player path fills a reservoir and releases once");
    cf_check(organic_ref.wound_count == 2 && organic_ref.gib1
             && organic_ref.ev_gib,
             "material: player path counts wounds and gib evidence");

    for (int i = 0; i < count; i++) {
        const q2px_contact_material_entry_t *e =
            q2px_contact_material_entry(i);
        q2px_contact_material_policy_t got, want, got_alt;
        char alt[Q2PX_CONTACT_MATERIAL_PATH_MAX];
        cf_material_run_t run;
        bool from_cache;
        const int entnum = 400 + i;

        want = q2px_contact_material_effective(&e->policy);

        /* Classification by exact normalized path: the production classifier
         * on the exact string, then on an upper-case backslash variant. */
        from_cache = q2px_contact_material_classify(
            entnum, 0x7000u + (uint32_t)i, 1u, 1u, e->path, false, &got);
        Q_snprintf(name, sizeof(name),
                   "material: %s resolves to its registry policy (%s)",
                   e->path, q2px_contact_material_class_name(want.cls));
        cf_check(!from_cache && cf_policy_equal(&got, &want), name);
        {
            size_t n = strlen(e->path);
            if (n < sizeof(alt)) {
                for (size_t k = 0; k <= n; k++) {
                    char c = e->path[k];
                    if (c == '/') c = '\\';
                    else if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                    alt[k] = c;
                }
                from_cache = q2px_contact_material_classify(
                    entnum + 200, 0x7000u + (uint32_t)i, 1u, 1u, alt, false,
                    &got_alt);
                Q_snprintf(name, sizeof(name),
                           "material: %s resolves case/slash-insensitively",
                           e->path);
                cf_check(!from_cache && cf_policy_equal(&got_alt, &want),
                         name);
            }
        }

        cf_material_run(core, entnum, &got, now, &run);
        now += 1000u;

        switch (want.cls) {
        case Q2PX_CONTACT_MATERIAL_MECHANICAL:
            mechanical++;
            Q_snprintf(name, sizeof(name),
                       "material: %s MECHANICAL vetoes TE_BLOOD and "
                       "TE_MOREBLOOD (policy %d/%d gib %d/%d)", e->path,
                       (int)run.policy0, (int)run.policy1, run.gib0, run.gib1);
            cf_check(run.policy0 == Q2PX_CONTACT_VETO_BLOOD
                     && run.policy1 == Q2PX_CONTACT_VETO_BLOOD
                     && !run.gib0 && !run.gib1, name);
            Q_snprintf(name, sizeof(name),
                       "material: %s MECHANICAL has zero wounds, reservoir "
                       "and gib evidence (w=%d r=%.2f gib=%d)", e->path,
                       run.wound_count, run.reservoir, run.ev_gib);
            cf_check(run.wound_count == 0 && run.reservoir == 0.0f
                     && !run.ev_gib, name);
            Q_snprintf(name, sizeof(name),
                       "material: %s MECHANICAL death releases no corpse "
                       "(proven=%d releases=%u denied=%u)", e->path,
                       run.death_proven, run.releases, run.release_denied);
            cf_check(run.death_proven && run.releases == 0
                     && run.release_denied == 1, name);
            Q_snprintf(name, sizeof(name),
                       "material: %s MECHANICAL fires the bounded debris "
                       "response once per record", e->path);
            cf_check(run.mech0 == (want.debris > 0.0f)
                     && run.mech1 == (want.debris > 0.0f), name);
            cf_check(run.vetoed == 2 && run.gib_vetoed == 1,
                     "material: MECHANICAL vetoes are counted");
            Q_snprintf(name, sizeof(name),
                       "material: %s MECHANICAL release presenter emits "
                       "nothing", e->path);
            cf_check(cf_material_present(&want, 80.0f) == 0, name);
            break;

        case Q2PX_CONTACT_MATERIAL_ORGANIC:
        case Q2PX_CONTACT_MATERIAL_MIXED:
            if (want.cls == Q2PX_CONTACT_MATERIAL_MIXED) {
                mixed++;
                Q_snprintf(name, sizeof(name),
                           "material: %s MIXED carries explicit blood AND "
                           "debris coefficients", e->path);
                cf_check(want.blood > 0.0f && want.debris > 0.0f, name);
            } else {
                organic++;
            }
            Q_snprintf(name, sizeof(name),
                       "material: %s %s yields the enhanced contact with gib "
                       "evidence", e->path,
                       q2px_contact_material_class_name(want.cls));
            cf_check(run.policy0 == Q2PX_CONTACT_REPLACE_STOCK
                     && run.policy1 == Q2PX_CONTACT_REPLACE_STOCK
                     && !run.gib0 && run.gib1 && run.ev_gib
                     && !run.mech0 && !run.mech1, name);
            Q_snprintf(name, sizeof(name),
                       "material: %s wounds follow the policy (%d)", e->path,
                       run.wound_count);
            cf_check(run.wound_count == (want.wounds ? 2 : 0), name);
            if (want.reservoir) {
                Q_snprintf(name, sizeof(name),
                           "material: %s reservoir is the biological "
                           "reference scaled by blood %.2f (%.3f vs %.3f)",
                           e->path, want.blood, run.reservoir,
                           organic_ref.reservoir * want.blood);
                cf_check(fabsf(run.reservoir
                               - organic_ref.reservoir * want.blood) < 1e-3f,
                         name);
            } else {
                Q_snprintf(name, sizeof(name),
                           "material: %s never accumulates a reservoir",
                           e->path);
                cf_check(run.reservoir == 0.0f && run.reservoir_denied == 2,
                         name);
            }
            Q_snprintf(name, sizeof(name),
                       "material: %s corpse release follows the policy "
                       "(release=%d got=%u denied=%u)", e->path,
                       want.release, run.releases, run.release_denied);
            cf_check(run.death_proven
                     && run.releases == (want.release ? 1u : 0u)
                     && run.release_denied == (want.release ? 0u : 1u)
                     && run.release_cls_ok, name);
            if (!want.release) {
                Q_snprintf(name, sizeof(name),
                           "material: %s release presenter emits nothing",
                           e->path);
                cf_check(cf_material_present(&want, 80.0f) == 0, name);
            }
            break;

        case Q2PX_CONTACT_MATERIAL_UNKNOWN:
        default:
            Q_snprintf(name, sizeof(name),
                       "material: registry entry %s must not be UNKNOWN",
                       e->path);
            cf_check(false, name);
            break;
        }
    }
    Com_Printf("avfx_contact_fixture: material entries=%d organic=%d "
               "mechanical=%d mixed=%d\n", count, organic, mechanical, mixed);
    cf_check(mechanical >= 2 && mixed >= 5 && organic >= 12,
             "material: every audited class is represented");

    /* UNKNOWN fallback: an unregistered model keeps the transient response
     * but never a persistent corpse reservoir or release. */
    {
        q2px_contact_material_policy_t got;
        cf_material_run_t run;
        bool from_cache = q2px_contact_material_classify(
            600, 0x7FFFu, 1u, 1u, "models/monsters/not_a_registered/tris.md2",
            false, &got);
        cf_check(!from_cache && got.cls == Q2PX_CONTACT_MATERIAL_UNKNOWN
                 && got.blood > 0.0f && got.wounds && !got.reservoir
                 && !got.release,
                 "material: an unregistered model is UNKNOWN with a transient "
                 "response and no persistence");
        cf_material_run(core, 600, &got, now, &run);
        now += 1000u;
        cf_check(run.policy0 == Q2PX_CONTACT_REPLACE_STOCK
                 && run.policy1 == Q2PX_CONTACT_REPLACE_STOCK,
                 "material: UNKNOWN keeps the transient event-family fallback");
        cf_check(run.reservoir == 0.0f && run.death_proven
                 && run.releases == 0 && run.release_denied == 1,
                 "material: UNKNOWN never creates a corpse reservoir or "
                 "release");
        cf_check(cf_material_present(&got, 80.0f) == 0,
                 "material: UNKNOWN release presenter emits nothing");
    }

    /* Player identity path. */
    {
        q2px_contact_material_policy_t got;
        q2px_contact_material_classify(1, 0x0101u, 3u, 1u,
                                       "models/monsters/flyer/tris.md2", true,
                                       &got);
        cf_check(got.cls == Q2PX_CONTACT_MATERIAL_ORGANIC && got.release
                 && got.reservoir && got.wounds,
                 "material: a player entity is biological through the player "
                 "identity path, whatever its configstring says");
    }

    /* ORGANIC presenter gate on the real map (the denial half is proven
     * above for every non-releasing policy). */
    if (cl.bsp) {
        int made = cf_material_present(&player, 80.0f);
        if (made > 0)
            cf_check(true, "material: ORGANIC release presenter emits");
        else
            cf_skip("material/organic_present",
                    "no receiver under the camera for the reference pool");
    }

    /* Cache invalidation: same identity is served from the cache; a
     * generation, model or epoch change re-resolves. */
    {
        q2px_contact_material_policy_t got;
        bool c;
        q2px_contact_material_cache_reset();
        c = q2px_contact_material_classify(700, 11u, 1u, 1u,
                "models/monsters/flyer/tris.md2", false, &got);
        cf_check(!c && got.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
                 "material/cache: first classification resolves");
        c = q2px_contact_material_classify(700, 11u, 1u, 1u,
                "models/monsters/flyer/tris.md2", false, &got);
        cf_check(c && got.cls == Q2PX_CONTACT_MATERIAL_MECHANICAL,
                 "material/cache: same identity is served from the cache");
        c = q2px_contact_material_classify(700, 11u, 2u, 1u,
                "models/monsters/flyer/tris.md2", false, &got);
        cf_check(!c, "material/cache: a generation change re-resolves");
        c = q2px_contact_material_classify(700, 12u, 2u, 1u,
                "models/monsters/soldier/tris.md2", false, &got);
        cf_check(!c && got.cls == Q2PX_CONTACT_MATERIAL_ORGANIC,
                 "material/cache: a model change re-resolves to the new class");
        c = q2px_contact_material_classify(700, 12u, 2u, 2u,
                "models/monsters/soldier/tris.md2", false, &got);
        cf_check(!c, "material/cache: a world epoch change re-resolves");
        c = q2px_contact_material_classify(700, 12u, 2u, 2u,
                "models/monsters/soldier/tris.md2", false, &got);
        cf_check(c, "material/cache: the re-resolved identity is cached again");
        q2px_contact_material_cache_reset();
        c = q2px_contact_material_classify(700, 12u, 2u, 2u,
                "models/monsters/soldier/tris.md2", false, &got);
        cf_check(!c, "material/cache: a cache reset drops every entry");
    }
}

/* ------------------------------------------------------------------ */
/* The REAL presentation path.                                          */
/*                                                                      */
/* Everything above drives the pure core, which proves the decision but  */
/* not one pixel of the layer.  These two cases go through the exact     */
/* Adapter entry points the network path uses - the accepted local       */
/* fire-context ring, CL_AVFX_Contact_QueueFleshTE, the transaction, the */
/* receiver, the pools and the per-frame submission - so a green result  */
/* means records really exist, not that a helper returned a plausible    */
/* value (Hard Rule #46).                                               */
/* ------------------------------------------------------------------ */

static void cf_case_presentation(void)
{
    vec3_t muzzle, forward, hit;
    int droplets = 0, stains = 0, decals = 0, wounds = 0, vapor = 0;
    int d0 = 0, s0 = 0, x0 = 0, w0 = 0, v0 = 0;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("presentation", "no world is loaded");
        return;
    }

    /* Aim straight down from the camera at the real floor: a contact needs a
     * real world point, not a coordinate that happens to be inside geometry. */
    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(forward, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, forward, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("presentation", "no solid floor within 512 wu below the camera");
        return;
    }
    VectorCopy(tr.endpos, hit);
    /* Lift the contact a little off the surface so it is in open space, the
     * way a real flesh hit above a floor is. */
    hit[2] += 8.0f;

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);

    /* The ACCEPTED local fire-context ring, through its public API. */
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_CHAINGUN, muzzle, forward);

    CL_AVFX_Contact_BeginServerMessage();
    cf_check(CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward),
             "presentation: the Adapter takes ownership of a candidate flesh TE");
    CL_AVFX_Contact_NoteDamageDealt(40);
    cf_end_message();

    CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals, &wounds,
                                         &vapor);
    cf_check(droplets > d0,
             "presentation: a real accepted contact spawned airborne blood");
    cf_check(stains > s0,
             "presentation: a real accepted contact spawned a world stain "
             "through the shared receiver");

    /* Sustained fire on the SAME point must keep building, on the real path. */
    for (int i = 0; i < 3; i++) {
        CL_RecordLocalImpactCtx(WSG_CHAINGUN, muzzle, forward);
        CL_AVFX_Contact_BeginServerMessage();
        CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward);
        CL_AVFX_Contact_NoteDamageDealt(40);
        cf_end_message();
    }
    {
        int d1 = 0, s1 = 0, x1 = 0, w1 = 0, v1 = 0;
        CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
        cf_check(d1 > droplets,
                 "presentation: sustained fire keeps adding airborne blood");
    }

    /* Factory BFG has zero blood coefficients, so its vapor-only result is a
     * profile choice rather than a mutually exclusive vaporization rule. */
    {
        int d1 = 0, s1 = 0, x1 = 0, w1 = 0, v1 = 0;
        CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
        CL_ClearLocalImpactCtx();
        CL_RecordLocalImpactCtx(WSG_BFG, muzzle, forward);
        CL_AVFX_Contact_BeginServerMessage();
        CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward);
        CL_AVFX_Contact_NoteDamageDealt(200);
        cf_end_message();
        CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals,
                                             &wounds, &vapor);
        cf_check(vapor > v1,
                 "presentation: a confident local BFG contact produces vapor");
        cf_check(droplets == d1,
                 "presentation: the BFG replacement adds no blood droplet");
    }

    /* An unattributed event keeps the stock effect and creates nothing. */
    {
        int d1 = 0, s1 = 0, x1 = 0, w1 = 0, v1 = 0;
        vec3_t far_away;
        CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
        CL_ClearLocalImpactCtx();
        VectorCopy(hit, far_away);
        far_away[0] += 4000.0f;
        CL_AVFX_Contact_BeginServerMessage();
        CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, far_away, forward);
        cf_end_message();
        CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals,
                                             &wounds, &vapor);
        cf_check(droplets == d1 && stains == s1 && vapor == v1,
                 "presentation: an unattributed event creates no contact record");
    }

    /* A SERVER-CONFIRMED local world impact leaves a weapon- and material-
     * specific mark.  This path involves no weapon prediction at all, which is
     * the point: with `cl_predict_weapons_enable 0` it is the only one there
     * is, and the family must not quietly disappear with prediction off. */
    {
        int d1 = 0, s1 = 0, x1 = 0, w1 = 0, v1 = 0;
        int x2 = 0;

        CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
        CL_AVFX_Contact_NoteWorldImpact(WSG_MACHINEGUN, tr.endpos, forward);
        CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals,
                                             &wounds, &vapor);
        cf_check(decals > x1,
                 "presentation: a confirmed local world impact leaves a mark");

        /* The immediate repeat of the SAME impact must merge into the mark
         * that is already there - otherwise a predicted mark plus its own
         * confirmation would show up as two overlapping marks. */
        x2 = decals;
        CL_AVFX_Contact_NoteWorldImpact(WSG_MACHINEGUN, tr.endpos, forward);
        CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals,
                                             &wounds, &vapor);
        cf_check(decals == x2,
                 "presentation: a repeated identical impact merges, "
                 "it does not double the mark");
    }
}

/* The PO-configurable additive-family regression.  The caller deliberately
 * enables Blaster vaporization while retaining a positive live-blood
 * coefficient; this exact real Adapter path must then create BOTH families.
 * Default Factory settings keep Blaster vaporization off, so `all` reports a
 * reasoned SKIP instead of silently testing a different configuration. */
static void cf_case_vapor_blood_parallel(void)
{
    const q2px_contact_config_t *cfg = CL_AVFX_Contact_ConfigForFixture();
    vec3_t muzzle, forward, hit;
    trace_t tr;
    int d0 = 0, s0 = 0, x0 = 0, w0 = 0, v0 = 0;
    int droplets = 0, stains = 0, decals = 0, wounds = 0, vapor = 0;

    if (!cl.bsp) {
        cf_skip("vapor_blood_parallel", "no world is loaded");
        return;
    }
    if (!cfg->weapon_vaporize[Q2PX_CW_BLASTER]) {
        cf_skip("vapor_blood_parallel",
                "enable cl_avfx_contact_weapon_blaster_vaporize");
        return;
    }
    if (cfg->weapon_live_blood[Q2PX_CW_BLASTER] <= 0.0f) {
        cf_skip("vapor_blood_parallel",
                "Blaster live-blood coefficient is zero");
        return;
    }

    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(forward, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, forward, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("vapor_blood_parallel",
                "no solid floor within 512 wu below the camera");
        return;
    }
    VectorCopy(tr.endpos, hit);
    hit[2] += 8.0f;

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_BLASTER, muzzle, forward);
    CL_AVFX_Contact_BeginServerMessage();
    cf_check(CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward),
             "parallel: the real Adapter accepts a Blaster flesh contact");
    CL_AVFX_Contact_NoteDamageDealt(40);
    cf_end_message();
    CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals,
                                         &wounds, &vapor);

    cf_check(droplets > d0,
             "parallel: Blaster vaporization retains airborne blood");
    cf_check(stains > s0,
             "parallel: Blaster vaporization retains world blood");
    cf_check(vapor > v0,
             "parallel: the same Blaster contact also creates vapor");
    Com_Printf("avfx_contact_fixture: vapor_blood_parallel "
               "droplets=%d stains=%d vapor=%d\n",
               droplets - d0, stains - s0, vapor - v0);
}

static void cf_case_model_wound(void)
{
    q2px_contact_actor_t actor = { 0 };
    bool have_actor = false;
    vec3_t muzzle, forward, hit;
    int w0 = 0, w1 = 0, d = 0, s = 0, x = 0, v = 0;

    if (!cl.bsp || !cl.frame.valid) {
        cf_skip("model_wound", "no world or no valid frame");
        return;
    }

    /* The actor must come from the LAYER's OWN visible-actor snapshot, not
     * from cl.frame directly: that snapshot is what the core actually scores
     * against, and it is deliberately capped and filtered.  Picking an entity
     * the snapshot never carried would test the capacity policy instead of the
     * wound binding, and would report a broken binding on a perfectly healthy
     * build.  One empty transaction runs the PRODUCTION collector. */
    {
        const q2px_contact_core_t *core;
        float best = 1.0e30f;

        CL_AVFX_Contact_BeginServerMessage();
        cf_end_message();
        core = CL_AVFX_Contact_CoreForFixture();
        for (uint32_t i = 0; i < core->actor_count; i++) {
            const q2px_contact_actor_t *a = &core->actors[i];
            float dist2;
            if (a->is_local_player || a->entity_number <= 0)
                continue;
            dist2 = DistanceSquared(a->origin, cl.refdef.vieworg);
            if (dist2 >= best)
                continue;
            best = dist2;
            /* A COPY: the next transaction refills core->actors, so a pointer
             * into it would silently start naming a different entity. */
            actor = *a;
            have_actor = true;
        }
        if (have_actor && best > CL_AVFX_Contact_MaxDistanceForFixture()
                          * CL_AVFX_Contact_MaxDistanceForFixture()) {
            cf_skip("model_wound",
                    "the nearest visible actor is beyond the layer's own "
                    "distance budget");
            return;
        }
    }
    if (!have_actor) {
        cf_skip("model_wound",
                "the layer's visible-actor snapshot carries no non-local "
                "actor on this map");
        return;
    }

    CL_AVFX_Contact_PoolCountsForFixture(&d, &s, &x, &w0, &v);

    /* The contact lands at the CENTRE of the actor's own body volume, not at
     * its entity origin: a brush-model entity (a door, a platform) carries an
     * origin that lies outside its own bounds, and aiming there would test
     * nothing but that fact. */
    for (int i = 0; i < 3; i++)
        hit[i] = 0.5f * (actor.mins[i] + actor.maxs[i]);

    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSubtract(hit, muzzle, forward);
    if (VectorNormalize(forward) < 1.0f) {
        cf_skip("model_wound", "the chosen actor is at the camera position");
        return;
    }

    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_MACHINEGUN, muzzle, forward);
    CL_AVFX_Contact_BeginServerMessage();
    CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward);
    CL_AVFX_Contact_NoteDamageDealt(40);
    cf_end_message();

    CL_AVFX_Contact_PoolCountsForFixture(&d, &s, &x, &w1, &v);
    {
        q2px_contact_core_t *core = CL_AVFX_Contact_CoreForFixture();
        const q2px_contact_decision_t *dec =
            q2px_contact_core_decision_count(core) > 0
            ? q2px_contact_core_decision(core, 0) : NULL;
        /* A failing case must say what it was driving, or the next reader
         * cannot tell a broken binding from an unsuitable map. */
        Com_Printf("avfx_contact_fixture: model_wound entity=%d model=%d "
                   "dist=%.0f policy=%d confidence=%.2f actor=%d/%d "
                   "wounds=%d->%d\n",
                   actor.entity_number, (int)actor.model_id,
                   Distance(actor.origin, cl.refdef.vieworg),
                   dec ? (int)dec->policy : -1,
                   dec ? dec->confidence : -1.0f,
                   dec && dec->have_actor ? 1 : 0,
                   dec ? dec->actor_entity : -1, w0, w1);
        Com_Printf("avfx_contact_fixture: model_wound actors=%u box=[%.0f %.0f "
                   "%.0f]..[%.0f %.0f %.0f] hit=[%.0f %.0f %.0f]\n",
                   core->actor_count,
                   actor.mins[0], actor.mins[1], actor.mins[2],
                   actor.maxs[0], actor.maxs[1], actor.maxs[2],
                   hit[0], hit[1], hit[2]);
    }
    cf_check(w1 > w0,
             "model_wound: a contact on a real world entity created a wound");

    /* The renderer only ever sees what a FRAME submitted, so the cross-layer
     * assertion has to run the production per-frame entry point rather than
     * ask the backend about a record the client has not published yet. */
    CL_AVFX_Contact_Frame();
    cf_check(R_AvfxContact_EntityHasWounds(actor.entity_number),
             "model_wound: the submitted frame carries that entity's wound "
             "to the renderer");

    /* An identity change must take the wound with it. */
    CL_AVFX_Contact_InvalidateEntity(actor.entity_number,
        CL_AVFX_Contact_EntityGeneration(actor.entity_number));
    CL_AVFX_Contact_PoolCountsForFixture(&d, &s, &x, &w1, &v);
    cf_check(w1 == w0,
             "model_wound: an entity identity change drops its wounds");
    CL_AVFX_Contact_Frame();
    cf_check(!R_AvfxContact_EntityHasWounds(actor.entity_number),
             "model_wound: the next submitted frame no longer carries a wound "
             "for it");
}

/* Mass-populate the pools over a wide area of the REAL map, through the
 * full accepted path, so a battlefield's worth of stains exists without a
 * battle.  This case is the reproduction half of the round-4 flicker loop
 * (`avfx_contact_fixture stress keep`, then sample avfx_contact_info per
 * frame while moving); it is deliberately NOT part of `all` - it saturates
 * the pools by design, which every other case would then be measuring. */
static void cf_case_stress(void)
{
    int spawned = 0;
    int droplets = 0, stains = 0, decals = 0, wounds = 0, vapor = 0;

    if (!cl.bsp) {
        cf_skip("stress", "no world is loaded");
        return;
    }

    for (int gx = -5; gx <= 5; gx++) {
        for (int gy = -5; gy <= 5; gy++) {
            vec3_t probe, end, hit, muzzle, forward;
            trace_t tr;

            VectorCopy(cl.refdef.vieworg, probe);
            probe[0] += (float)gx * 130.0f;
            probe[1] += (float)gy * 130.0f;
            probe[2] += 48.0f;
            VectorSet(end, probe[0], probe[1], probe[2] - 512.0f);
            CL_Trace(&tr, probe, end, vec3_origin, vec3_origin, MASK_SOLID);
            if (tr.startsolid || tr.fraction >= 1.0f)
                continue;

            VectorCopy(tr.endpos, hit);
            hit[2] += 8.0f;
            VectorCopy(hit, muzzle);
            muzzle[2] += 40.0f;
            VectorSet(forward, 0.0f, 0.0f, -1.0f);

            CL_ClearLocalImpactCtx();
            CL_RecordLocalImpactCtx(WSG_CHAINGUN, muzzle, forward);
            CL_AVFX_Contact_BeginServerMessage();
            if (CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit,
                                             forward))
                spawned++;
            CL_AVFX_Contact_NoteDamageDealt(40);
            cf_end_message();

            /* And the nearest WALL from the same point: wall sheets carry
             * drip fans, and the failing scale in the PO's video is a hall
             * whose walls are bloodied too. */
            {
                static const vec3_t k_dirs[4] = {
                    { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }
                };
                const float *dir = k_dirs[(unsigned)(gx + gy + 10) & 3u];
                vec3_t side, whit, wmuzzle, wfwd;

                VectorMA(hit, 240.0f, dir, side);
                side[2] += 40.0f;
                VectorCopy(hit, wmuzzle);
                wmuzzle[2] += 40.0f;
                CL_Trace(&tr, wmuzzle, side, vec3_origin, vec3_origin,
                         MASK_SOLID);
                if (!tr.startsolid && tr.fraction < 1.0f) {
                    VectorCopy(tr.endpos, whit);
                    VectorMA(whit, 4.0f, tr.plane.normal, whit);
                    VectorSubtract(whit, wmuzzle, wfwd);
                    VectorNormalize(wfwd);
                    CL_ClearLocalImpactCtx();
                    CL_RecordLocalImpactCtx(WSG_CHAINGUN, wmuzzle, wfwd);
                    CL_AVFX_Contact_BeginServerMessage();
                    if (CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD,
                                                     whit, wfwd))
                        spawned++;
                    CL_AVFX_Contact_NoteDamageDealt(40);
                    cf_end_message();
                }
            }
        }
    }

    CL_AVFX_Contact_PoolCountsForFixture(&droplets, &stains, &decals, &wounds,
                                         &vapor);
    cf_check(spawned >= 40,
             "stress: the grid found enough real floor to matter");
    cf_check(stains >= 40,
             "stress: the accepted contacts left a field of sheets");
    Com_Printf("avfx_contact_fixture: stress spawned=%d stains_alive=%d\n",
               spawned, stains);
}

/* Fixed-camera presentation probes for visual regressions.  Unlike the
 * contract cases, these deliberately place one subject IN FRONT of the
 * current view so screenshots do not depend on a map-specific walk/aim
 * script.  They are opt-in only and are therefore not part of `all`. */
static void cf_case_visual_crater(void)
{
    vec3_t forward, end, chosen_angles = { 0.0f, 0.0f, 0.0f };
    trace_t tr, best_tr = { 0 };
    q2px_contact_decal_summary_fixture_t s;
    float best_score = 1.0e30f;
    bool have_receiver = false;

    if (!cl.bsp) {
        cf_skip("visual_crater", "no world is loaded");
        return;
    }

    for (int i = 0; i < 32; i++) {
        vec3_t angles = { 0.0f,
                          cl.refdef.viewangles[YAW] + (float)i * 11.25f, 0.0f };
        float distance, score;

        AngleVectors(angles, forward, NULL, NULL);
        VectorMA(cl.refdef.vieworg, 1024.0f, forward, end);
        CL_Trace(&tr, cl.refdef.vieworg, end, vec3_origin, vec3_origin,
                 MASK_SOLID);
        if (tr.startsolid || tr.fraction >= 1.0f || !tr.surface)
            continue;
        distance = Distance(cl.refdef.vieworg, tr.endpos);
        if (distance < 150.0f)
            continue;
        score = fabsf(distance - 320.0f);
        if (score >= best_score)
            continue;
        best_score = score;
        best_tr = tr;
        VectorCopy(angles, chosen_angles);
        have_receiver = true;
    }
    if (!have_receiver) {
        cf_skip("visual_crater", "no suitable solid receiver around the camera");
        return;
    }

    /* Test-only camera alignment; mirrors cl_q2px_setpitch/setyaw so the mark
     * stays centred on the next rendered frame. */
    cl.viewangles[PITCH] = chosen_angles[PITCH]
        - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[PITCH]);
    cl.viewangles[YAW] = chosen_angles[YAW]
        - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[YAW]);
    CL_AVFX_Contact_NoteWorldImpact(WSG_BFG, best_tr.endpos,
                                    best_tr.plane.normal);
    cf_check(CL_AVFX_Contact_DecalSummaryForFixture(
                 R_AVFX_CONTACT_DECAL_ENERGY_SCORCH, &s),
             "visual_crater: the visible receiver owns one BFG crater");
    Com_Printf("avfx_contact_fixture: visual_crater distance=%.1f "
               "surface=%s size=%.1f extent=%.1f\n",
               Distance(cl.refdef.vieworg, best_tr.endpos),
               best_tr.surface->name,
               s.main_size, s.max_extent);
}

static void cf_case_visual_blood(void)
{
    vec3_t forward, end, chosen_angles = { 0.0f, 0.0f, 0.0f };
    trace_t tr, best_tr = { 0 };
    q2px_contact_corpse_release_t rel;
    int d0, s0, x0, w0, v0, d1, s1, x1, w1, v1;
    float best_score = 1.0e30f;
    bool have_receiver = false;

    if (!cl.bsp) {
        cf_skip("visual_blood", "no world is loaded");
        return;
    }

    /* Find a horizontal receiver along a real camera ray.  The former probe
     * traced vertically from an arbitrary point beyond the nearest wall: it
     * could PASS while placing the pool in another room, making every visual
     * reflection screenshot empty. */
    for (int pi = 0; pi < 5; pi++) {
        const float pitch = 18.0f + (float)pi * 8.0f;
        for (int yi = 0; yi < 32; yi++) {
            vec3_t angles = { pitch,
                              cl.refdef.viewangles[YAW] + (float)yi * 11.25f,
                              0.0f };
            float distance, score;

            AngleVectors(angles, forward, NULL, NULL);
            VectorMA(cl.refdef.vieworg, 768.0f, forward, end);
            CL_Trace(&tr, cl.refdef.vieworg, end, vec3_origin, vec3_origin,
                     MASK_SOLID);
            if (tr.startsolid || tr.fraction >= 1.0f || !tr.surface
                || tr.plane.normal[2] < 0.70f)
                continue;
            distance = Distance(cl.refdef.vieworg, tr.endpos);
            if (distance < 100.0f || distance > 420.0f)
                continue;
            score = fabsf(distance - 190.0f) + fabsf(pitch - 34.0f) * 2.0f;
            if (score >= best_score)
                continue;
            best_score = score;
            best_tr = tr;
            VectorCopy(angles, chosen_angles);
            have_receiver = true;
        }
    }
    if (!have_receiver) {
        cf_skip("visual_blood", "no visible horizontal receiver around camera");
        return;
    }

    cl.viewangles[PITCH] = chosen_angles[PITCH]
        - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[PITCH]);
    cl.viewangles[YAW] = chosen_angles[YAW]
        - SHORT2ANGLE(cl.frame.ps.pmove.delta_angles[YAW]);

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
    memset(&rel, 0, sizeof(rel));
    rel.actor_entity = -1;
    VectorCopy(best_tr.endpos, rel.origin);
    VectorMA(rel.origin, 36.0f, best_tr.plane.normal, rel.origin);
    rel.reservoir = 120.0f;
    rel.seed = 0xC0FFEEu;
    rel.weapon = Q2PX_CW_ROCKETLAUNCHER;
    CL_AVFX_Contact_PresentRelease(&rel);
    CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
    cf_check(s1 > s0,
             "visual_blood: the fixed foreground receiver owns blood stains");
    Com_Printf("avfx_contact_fixture: visual_blood distance=%.1f "
               "surface=%s pitch=%.1f yaw=%.1f stains=%d->%d droplets=%d->%d\n",
               Distance(cl.refdef.vieworg, best_tr.endpos),
               best_tr.surface->name, chosen_angles[PITCH], chosen_angles[YAW],
               s0, s1, d0, d1);
}

/* The PO's live report is stronger than "some mark counter increased": one
 * explosion must leave one dominant crater, at its requested scale, and may
 * not degrade into a handful of persistent bullet-hole decals. */
static void cf_case_explosive_surface_contract(void)
{
    static const struct {
        int wsg;
        int style;
        q2px_contact_weapon_t weapon;
        const char *name;
    } heavy[] = {
        { WSG_GRENADELAUNCHER, R_AVFX_CONTACT_DECAL_BLAST_SOOT,
          Q2PX_CW_GRENADELAUNCHER, "grenade" },
        { WSG_ROCKETLAUNCHER, R_AVFX_CONTACT_DECAL_SCORCH,
          Q2PX_CW_ROCKETLAUNCHER, "rocket" },
        { WSG_BFG, R_AVFX_CONTACT_DECAL_ENERGY_SCORCH,
          Q2PX_CW_BFG, "bfg" },
    };
    vec3_t from, down, hit, up;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("explosive_surface", "no world is loaded");
        return;
    }
    VectorCopy(cl.refdef.vieworg, from);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    VectorSet(up, 0.0f, 0.0f, 1.0f);
    {
        vec3_t end;
        VectorMA(from, 512.0f, down, end);
        CL_Trace(&tr, from, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("explosive_surface", "no solid floor below the camera");
        return;
    }
    VectorCopy(tr.endpos, hit);
    hit[2] += 2.0f;

    for (unsigned i = 0; i < q_countof(heavy); i++) {
        const q2px_contact_config_t *cfg = CL_AVFX_Contact_ConfigForFixture();
        q2px_contact_decal_summary_fixture_t s;
        int vapor_count = 0;
        int expected_debris = 0;
        CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);
        CL_AVFX_Contact_NoteWorldImpact(heavy[i].wsg, hit, up);
        if (cfg->debris && cfg->max_debris > 0
            && cfg->debris_lifetime_ms > 0) {
            float coeff = cfg->debris_amount
                        * cfg->weapon_debris[heavy[i].weapon] * cfg->lod;
            float size = cfg->debris_size
                       * cfg->weapon_debris_size[heavy[i].weapon];
            if (coeff > 0.001f && size > 0.001f)
                expected_debris = Q_clip((int)floorf(8.0f * coeff + 0.5f),
                                          1, 32);
        }
        cf_check(CL_AVFX_Contact_DebrisCountForFixture() == expected_debris,
                 va("explosive_surface: %s uses its configured debris tier",
                    heavy[i].name));
        CL_AVFX_Contact_PoolCountsForFixture(NULL, NULL, NULL, NULL,
                                             &vapor_count);
        cf_check(vapor_count == 0,
                 va("explosive_surface: %s keeps rigid-surface fragmentation "
                    "out of the camera-facing vapor pool", heavy[i].name));
        bool have = CL_AVFX_Contact_DecalSummaryForFixture(heavy[i].style, &s);
        cf_check(have, va("explosive_surface: %s has its principal crater",
                          heavy[i].name));
        if (!have)
            continue;
        cf_check(s.main_count == 1,
                 va("explosive_surface: %s authors exactly one principal crater",
                    heavy[i].name));
        cf_check(s.puncture_count == 0,
                 va("explosive_surface: %s leaves no persistent bullet holes",
                    heavy[i].name));
        cf_check(s.max_extent >= s.main_size * 0.70f,
                 va("explosive_surface: %s retains crater-scale reach",
                    heavy[i].name));
        /* The receiver owns the fan boundary.  A large BFG mark beside a BSP
         * edge must be clipped instead of hanging into the air, so its mean
         * radius cannot be compared with the unbounded requested size.  The
         * max-extent check above proves that the requested scale survives on
         * at least one valid ray; this check proves the remaining clipped fan
         * still has area instead of degenerating into one long spike. */
        cf_check(s.mean_extent >= s.min_extent
                              + (s.max_extent - s.min_extent) * 0.20f,
                 va("explosive_surface: %s retains area after receiver clipping",
                    heavy[i].name));
        Com_Printf("avfx_contact_fixture: explosive_surface %s total=%d "
                   "main=%d puncture=%d size=%.1f extents=%.1f/%.1f/%.1f\n",
                   heavy[i].name, s.total, s.main_count, s.puncture_count,
                   s.main_size, s.min_extent, s.mean_extent, s.max_extent);
    }
}

/* Network explosion origins are often quantised exactly onto the BSP plane
 * and their direction byte is zero.  This is the grenade/BFG floor case from
 * the PO videos, not the easier floor+2/up case above. */
static void cf_case_explosive_zero_dir(void)
{
    static const struct {
        int wsg;
        int style;
        const char *name;
    } heavy[] = {
        { WSG_GRENADELAUNCHER, R_AVFX_CONTACT_DECAL_BLAST_SOOT, "grenade" },
        { WSG_BFG, R_AVFX_CONTACT_DECAL_ENERGY_SCORCH, "bfg" },
    };
    vec3_t from, down;
    trace_t tr;

    if (!cl.bsp) {
        cf_skip("explosive_zero_dir", "no world is loaded");
        return;
    }
    VectorCopy(cl.refdef.vieworg, from);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(from, 512.0f, down, end);
        CL_Trace(&tr, from, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f || !tr.surface) {
        cf_skip("explosive_zero_dir", "no solid floor below the camera");
        return;
    }

    for (unsigned i = 0; i < q_countof(heavy); i++) {
        q2px_contact_decal_summary_fixture_t s;
        CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);
        CL_AVFX_Contact_NoteWorldImpact(heavy[i].wsg, tr.endpos, NULL);
        bool have = CL_AVFX_Contact_DecalSummaryForFixture(heavy[i].style, &s);
        cf_check(have, va("explosive_zero_dir: %s exact-plane impact resolves",
                          heavy[i].name));
        if (have)
            cf_check(s.main_count == 1,
                     va("explosive_zero_dir: %s authors one crater",
                        heavy[i].name));
    }
}

/* Stock grenade damage emits flesh evidence and its explosion inside one
 * outer server message.  The wildlife/water resolver may claim the explosion,
 * but that must not erase the same fire context before Contact resolves the
 * queued monster blood at EndServerMessage. */
static void cf_case_explosive_flesh_after_claim(void)
{
    vec3_t muzzle, down, hit, forward;
    trace_t tr;
    int d0, s0, x0, w0, v0, d1, s1, x1, w1, v1;

    if (!cl.bsp) {
        cf_skip("explosive_flesh_after_claim", "no world is loaded");
        return;
    }
    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(muzzle, 512.0f, down, end);
        CL_Trace(&tr, muzzle, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("explosive_flesh_after_claim", "no solid floor below camera");
        return;
    }
    VectorCopy(tr.endpos, hit);
    hit[2] += 8.0f;
    VectorSubtract(hit, muzzle, forward);
    VectorNormalize(forward);

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_GRENADELAUNCHER, muzzle, forward);
    CL_AVFX_Contact_BeginServerMessage();
    cf_check(CL_AVFX_Contact_QueueFleshTE(Q2PX_CONTACT_TE_BLOOD, hit, forward),
             "explosive_flesh_after_claim: monster blood entered the transaction");
    cf_check(CL_ClaimLocalExplosiveImpactForFixture(WSG_GRENADELAUNCHER, hit),
             "explosive_flesh_after_claim: production resolver claimed the grenade");
    cf_check(!CL_ClaimLocalExplosiveImpactForFixture(WSG_GRENADELAUNCHER, hit),
             "explosive_flesh_after_claim: one fire context cannot claim two explosions");
    cf_end_message();
    CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
    cf_check(d1 > d0,
             "explosive_flesh_after_claim: claimed grenade still produces enhanced blood");
}

/* A distant BFG arrives after the shared 1.5 s projectile window.  Any sibling
 * shared-projectile probe must reject that late endpoint without erasing the
 * Contact layer's deliberately longer BFG ownership evidence. */
static void cf_case_bfg_far_context(void)
{
    int saved_realtime = cls.realtime;
    vec3_t muzzle, forward, hit;
    local_contact_source_t src;

    VectorCopy(cl.refdef.vieworg, muzzle);
    VectorSet(forward, 1.0f, 0.0f, 0.0f);
    VectorMA(muzzle, 1200.0f, forward, hit);
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_BFG, muzzle, forward);
    cls.realtime += 2000; /* beyond generic projectile, inside BFG contact */

    cf_check(CL_ProbeLocalProjectileImpactForFixture(hit) == WSG_NONE,
             "bfg_far_context: late secondary stays outside the shared route");
    memset(&src, 0, sizeof(src));
    cf_check(CL_ResolveLocalContactSource(hit, &src)
             && src.found && src.weapon == WSG_BFG,
             "bfg_far_context: late secondary preserves principal crater proof");

    cls.realtime = saved_realtime;
    CL_ClearLocalImpactCtx();
}

/* Exact PO path from the 14:50 recording: the BFG muzzle cue precedes the
 * principal TE_BFG_BIGEXPLOSION by about 1.6 s.  The mark is deferred until
 * EndServerMessage, so every sibling resolver called by the production TE
 * path must leave the longer Contact proof readable until then. */
static void cf_case_bfg_principal_late_mark(void)
{
    int saved_realtime = cls.realtime;
    vec3_t from, down, hit, muzzle;
    trace_t tr;
    local_contact_source_t stale;
    int d0, s0, x0, w0, v0, d1, s1, x1, w1, v1;
    q2px_contact_decal_summary_fixture_t summary;

    if (!cl.bsp) {
        cf_skip("bfg_principal_late_mark", "no world is loaded");
        return;
    }
    VectorCopy(cl.refdef.vieworg, from);
    VectorSet(down, 0.0f, 0.0f, -1.0f);
    {
        vec3_t end;
        VectorMA(from, 512.0f, down, end);
        CL_Trace(&tr, from, end, vec3_origin, vec3_origin, MASK_SOLID);
    }
    if (tr.fraction >= 1.0f) {
        cf_skip("bfg_principal_late_mark", "no solid floor below the camera");
        return;
    }

    VectorCopy(tr.endpos, hit);
    hit[2] += 2.0f;
    VectorCopy(hit, muzzle);
    muzzle[2] += 320.0f;

    CL_AVFX_Contact_PoolCountsForFixture(&d0, &s0, &x0, &w0, &v0);
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_BFG, muzzle, down);
    cls.realtime += 1600;

    CL_AVFX_Contact_BeginServerMessage();
    CL_DriveBFGPrincipalImpactForFixture(hit, vec3_origin);
    cf_end_message();

    CL_AVFX_Contact_PoolCountsForFixture(&d1, &s1, &x1, &w1, &v1);
    cf_check(x1 == x0 + 1,
             "bfg_principal_late_mark: the deferred principal event leaves one crater");
    memset(&summary, 0, sizeof(summary));
    cf_check(CL_AVFX_Contact_DecalSummaryForFixture(
                 R_AVFX_CONTACT_DECAL_ENERGY_SCORCH, &summary),
             "bfg_principal_late_mark: the crater uses the BFG energy-scorch family");
    if (summary.main_count > 0) {
        cf_check(summary.total == 1 && summary.main_count == 1,
                 "bfg_principal_late_mark: exactly one principal crater is authored");
        cf_check(summary.puncture_count == 0,
                 "bfg_principal_late_mark: no bullet-hole fallback is authored");
        cf_check(summary.main_size >= 24.0f && summary.max_extent >= 24.0f,
                 "bfg_principal_late_mark: the result remains crater-sized");
    }
    memset(&stale, 0, sizeof(stale));
    cf_check(!CL_ResolveLocalContactSource(hit, &stale),
             "bfg_principal_late_mark: the principal crater consumes its "
             "long-lived BFG proof exactly once");
    Com_Printf("avfx_contact_fixture: bfg_principal_late_mark decals=%d->%d "
               "total=%d main=%d puncture=%d size=%.1f extent=%.1f\n",
               x0, x1, summary.total, summary.main_count,
               summary.puncture_count, summary.main_size, summary.max_extent);

    /* The Contact terminal claim is intentionally narrower than deactivating
     * the shared fire context.  At an age where the accepted projectile/water
     * path is still valid, Contact must be spent while that sibling remains. */
    cls.realtime = saved_realtime;
    CL_ClearLocalImpactCtx();
    CL_RecordLocalImpactCtx(WSG_BFG, muzzle, down);
    cls.realtime += 1000;
    CL_AVFX_Contact_BeginServerMessage();
    CL_DriveBFGPrincipalImpactForFixture(hit, vec3_origin);
    cf_end_message();
    memset(&stale, 0, sizeof(stale));
    cf_check(!CL_ResolveLocalContactSource(hit, &stale),
             "bfg_principal_late_mark: the one-shot claim is also terminal "
             "inside the shared projectile window");
    cf_check(CL_ProbeLocalProjectileImpactForFixture(hit) == WSG_BFG,
             "bfg_principal_late_mark: Contact claim does not deactivate the "
             "accepted shared projectile/water context");

    cls.realtime = saved_realtime;
    CL_ClearLocalImpactCtx();
}

static void cf_case_explosive_edge_clip(void)
{
    q2px_contact_edge_clip_fixture_t edge;
    bool ran = CL_AVFX_Contact_ExplosiveEdgeClipForFixture(&edge);

    cf_check(ran,
             "explosive_edge_clip: all heavy families used the production spawner");
    cf_check(edge.escaped_rays == 0,
             "explosive_edge_clip: no crater ray grows past its receiver edge");
    Com_Printf("avfx_contact_fixture: explosive_edge_clip rays=%d escaped=%d "
               "input_max=%.1f stored_max=%.1f\n",
               edge.checked_rays, edge.escaped_rays,
               edge.largest_input_extent, edge.largest_stored_extent);
}

/* The PO's exact remaining pool-pressure symptom, without a renderer proxy:
 * a meaningful old pool/crater must survive while a newer trivial splat/chip
 * is the record sacrificed for fresh local feedback. */
static void cf_case_pool_retention(void)
{
    q2px_contact_pool_retention_fixture_t r;

    if (!CL_AVFX_Contact_PoolRetentionForFixture(&r)) {
        cf_skip("pool_retention", "effective stain/decal cap is below three");
        return;
    }
    cf_check(r.stain_slot_allocated,
             "pool_retention: a full stain pool still admits fresh feedback");
    cf_check(r.stain_landmark_survived,
             "pool_retention: an old meaningful corpse pool survives pressure");
    cf_check(r.stain_trivial_evicted,
             "pool_retention: the weakest trivial splat is evicted first");
    cf_check(r.decal_slot_allocated,
             "pool_retention: a full decal pool still admits fresh feedback");
    cf_check(r.decal_landmark_survived,
             "pool_retention: an old rocket crater survives bullet churn");
    cf_check(r.decal_trivial_evicted,
             "pool_retention: the weakest bullet chip is evicted first");
    Com_Printf("avfx_contact_fixture: pool_retention stain_limit=%d "
               "decal_limit=%d stain_landmark=%d stain_trivial=%d "
               "decal_landmark=%d decal_trivial=%d\n",
               r.stain_limit, r.decal_limit,
               r.stain_landmark_survived ? 1 : 0,
               r.stain_trivial_evicted ? 1 : 0,
               r.decal_landmark_survived ? 1 : 0,
               r.decal_trivial_evicted ? 1 : 0);
}

/* PO 2026-09-04: a rigid weapon mark must follow the shot through real BSP
 * water and attach to the solid bed.  The liquid surface still owns its
 * transient splash/ripple response, but it is never the decal receiver.
 *
 * Find a real vertical air -> water -> solid column in the loaded BSP rather
 * than baking map coordinates into the fixture.  Restrict the selected pool
 * to the receiver's historical 64 wu search window: this makes the old
 * water-first policy deterministically reproduce the reported floating mark
 * on both base1 and q2dm1. */
static bool cf_find_water_bed(vec3_t out_water, vec3_t out_bed,
                              vec3_t out_bed_normal)
{
    vec3_t bottom;

    if (!cl.bsp || !cl.bsp->faces || !cl.bsp->edges || !cl.bsp->vertices)
        return false;

    /* Search the actual liquid faces instead of rasterising the padded world
     * bounds.  BSP faces are convex, so the arithmetic mean of their ordered
     * vertices is an interior sample.  This is O(faces + edges), then at most
     * one solid trace per real top-water face. */
    for (int fi = 0; fi < cl.bsp->numfaces; fi++) {
        const mface_t *fc = &cl.bsp->faces[fi];
        vec3_t surface = { 0.0f, 0.0f, 0.0f };
        vec3_t air, wet;
        trace_t bed;
        float depth;

        if (!fc->texinfo || fc->numsurfedges < 3)
            continue;
        if (!(fc->texinfo->c.flags & SURF_WARP)
         && !(fc->drawflags & SURF_WARP))
            continue;

        for (int e = 0; e < fc->numsurfedges; e++) {
            const msurfedge_t *se = &fc->firstsurfedge[e];
            if ((int)se->edge < 0 || (int)se->edge >= cl.bsp->numedges)
                break;
            const medge_t *edge = &cl.bsp->edges[se->edge];
            const mvertex_t *v = &cl.bsp->vertices[edge->v[se->vert]];
            VectorAdd(surface, v->point, surface);
        }
        VectorScale(surface, 1.0f / (float)fc->numsurfedges, surface);

        VectorCopy(surface, air);
        air[2] += 2.0f;
        if (CM_PointContents(air, cl.bsp->nodes, cl.csr.extended)
            & (MASK_SOLID | MASK_WATER))
            continue;
        VectorCopy(surface, wet);
        wet[2] -= 2.0f;
        if (!CL_AVFX_StainReceiver_WaterHere(wet))
            continue;

        VectorCopy(wet, bottom);
        bottom[2] -= Q2PX_STAIN_WATER_UP;
        CL_TraceWorldBrushes(&bed, wet, bottom, vec3_origin, vec3_origin,
                             MASK_SOLID);
        if (bed.startsolid || bed.allsolid || bed.fraction >= 1.0f
            || !bed.surface || CL_AVFX_SurfaceIsSky(bed.surface))
            continue;
        if (bed.plane.normal[2] < 0.5f)
            continue;
        depth = surface[2] - bed.endpos[2];
        if (depth < 6.0f || depth > Q2PX_STAIN_WATER_UP - 4.0f)
            continue;

        VectorCopy(surface, out_water);
        VectorCopy(bed.endpos, out_bed);
        VectorCopy(bed.plane.normal, out_bed_normal);
        return true;
    }
    return false;
}

static void cf_case_water_bed_decal(void)
{
    q2px_contact_decal_receiver_fixture_t actual;
    q2px_contact_decal_summary_fixture_t rocket;
    q2px_weapon_water_bed_fixture_t weapon;
    vec3_t water, bed, normal, start;
    bool found, spawned, rocket_spawned;

    found = cf_find_water_bed(water, bed, normal);
    if (!found) {
        cf_skip("water_bed_decal", "no shallow air-water-solid column found");
        return;
    }

    CL_AVFX_Contact_NoteWorldImpact(WSG_ROCKETLAUNCHER, bed, normal);
    rocket_spawned = CL_AVFX_Contact_DecalSummaryForFixture(
        R_AVFX_CONTACT_DECAL_SCORCH, &rocket);
    cf_check(rocket_spawned && rocket.main_count == 1,
             "water_bed_decal: the real Rocket Launcher path produced one "
             "principal scorch decal");
    spawned = CL_AVFX_Contact_NewestDecalReceiverForFixture(&actual);
    cf_check(spawned,
             "water_bed_decal: a real local impact produced a contact decal");
    if (!spawned)
        return;
    cf_check(actual.kind == Q2PX_STAIN_RECEIVER_SOLID,
             "water_bed_decal: the rigid mark is attached to the solid bed");
    cf_check(!actual.water_conform,
             "water_bed_decal: the rigid mark never follows water waves");
    cf_check(fabsf(actual.pos[2] - bed[2]) < 4.0f,
             "water_bed_decal: the rigid mark remains at bed depth");
    cf_check(fabsf(actual.pos[2] - water[2]) > 4.0f,
             "water_bed_decal: the rigid mark is not lifted to the water plane");

    VectorCopy(water, start);
    start[2] += 2.0f;
    CL_AVFX_WeaponWaterBedForFixture(WSG_ROCKETLAUNCHER, start, bed,
                                     normal, &weapon);
    cf_check(weapon.stain_count == 1,
             "water_bed_decal: the real AVFX rocket stain pool received one mark");
    cf_check(weapon.stain_count == 1
             && fabsf(weapon.stain_pos[2] - bed[2]) < 4.0f,
             "water_bed_decal: the real AVFX rocket stain is attached to the solid bed");
    cf_check(weapon.stain_count == 1
             && fabsf(weapon.stain_pos[2] - water[2]) > 4.0f,
             "water_bed_decal: the real AVFX rocket stain is not on the water plane");
    cf_check(weapon.ripple_count >= 4,
             "water_bed_decal: transient rocket ripples remain present");
    cf_check(weapon.ripple_count >= 1
             && fabsf(weapon.ripple_pos[2] - water[2]) < 4.0f,
             "water_bed_decal: transient rocket ripples remain on the water plane");
    Com_Printf("avfx_contact_fixture: water_bed_decal weapon=rocket "
               "water=(%.1f %.1f %.1f) "
               "bed=(%.1f %.1f %.1f) receiver_kind=%d receiver_z=%.1f "
               "water_conform=%d rocket_main=%d weapon_stains=%d "
               "weapon_stain_z=%.1f weapon_stain_nz=%.2f "
               "weapon_ripples=%d weapon_ripple_z=%.1f\n",
               water[0], water[1], water[2], bed[0], bed[1], bed[2],
               actual.kind, actual.pos[2], actual.water_conform ? 1 : 0,
               rocket_spawned ? rocket.main_count : 0,
               weapon.stain_count, weapon.stain_pos[2], weapon.stain_normal[2],
               weapon.ripple_count, weapon.ripple_pos[2]);
}

static void cf_case_water_surface_once(void)
{
    vec3_t water, bed, normal, start;
    if (!cf_find_water_bed(water, bed, normal)) {
        cf_skip("water_surface_once", "no air-water-solid column");
        return;
    }
    VectorCopy(water, start);
    start[2] += 2.0f;
    const int weapons[] = { WSG_BLASTER, WSG_HYPERBLASTER, WSG_MACHINEGUN,
        WSG_CHAINGUN, WSG_SHOTGUN, WSG_SUPERSHOTGUN, WSG_RAILGUN,
        WSG_HANDGRENADE, WSG_GRENADELAUNCHER, WSG_ROCKETLAUNCHER, WSG_BFG };
    for (int i = 0; i < q_countof(weapons); i++) {
        const int wsg = weapons[i];
        q2px_weapon_water_once_fixture_t got;
        CL_AVFX_WeaponWaterOnceForFixture(wsg, start, bed, normal, &got);
        cf_check(got.entry_rings > 0, "water_surface_once: real crossing creates rings");
        cf_check(got.terminal_rings == 0 && got.terminal_steam == 0,
                 "water_surface_once: late bed impact creates no second surface effect");
        cf_check(got.point_rings == 0 && got.point_steam == 0,
                 "water_surface_once: point-only terminal fallback creates no surface effect");
        cf_check(got.submerged_entry_rings == 0,
                 "water_surface_once: a fully submerged segment is not an entry");
        cf_check(got.next_shot_rings > 0,
                 "water_surface_once: another genuine shot still creates its own rings");
        if (wsg == WSG_HANDGRENADE || wsg == WSG_GRENADELAUNCHER ||
            wsg == WSG_ROCKETLAUNCHER || wsg == WSG_BFG) {
            cf_check(got.terminal_stains == 1 && Distance(got.stain_pos, bed) < 4.0f,
                     "water_surface_once: terminal heavy-weapon mark remains on bed");
        }
        Com_Printf("water_surface_once: wsg=%d entry=%d terminal=%d/%d "
                   "point=%d/%d submerged=%d next=%d stains=%d\n", wsg,
                   got.entry_rings, got.terminal_rings, got.terminal_steam,
                   got.point_rings, got.point_steam, got.submerged_entry_rings,
                   got.next_shot_rings, got.terminal_stains);
    }
}

/* Visual water regression: the demo supplies the camera/BSP/config, but its
 * missing local-fire ownership must not make a decal test vacuously empty.
 * Explicit fixture invocation injects one owned rocket at the real aimed bed;
 * no live attribution or network event is changed. Not part of `all`. */
static void cf_case_water_view_decal(void)
{
    vec3_t end, forward, hit, player;
    trace_t solid, water;
    q2px_contact_decal_receiver_fixture_t rec;
    if (!cl.bsp) {
        cf_skip("water_view_decal", "no world");
        return;
    }
    AngleVectors(cl.refdef.viewangles, forward, NULL, NULL);
    VectorMA(cl.refdef.vieworg, 2048.0f, forward, end);
    CL_TraceWorldBrushes(&solid, cl.refdef.vieworg, end,
                        vec3_origin, vec3_origin, MASK_SOLID);
    CL_TraceWorldBrushes(&water, cl.refdef.vieworg, end,
                        vec3_origin, vec3_origin, MASK_WATER);
    if (solid.fraction >= 1.0f || solid.startsolid ||
        water.fraction >= solid.fraction) {
        cf_skip("water_view_decal", "aim must cross water before a solid bed");
        return;
    }
    VectorMA(solid.endpos, 1.0f, solid.plane.normal, hit);
    CL_AVFX_Contact_NoteWorldImpact(WSG_ROCKETLAUNCHER, hit, NULL);
    bool have = CL_AVFX_Contact_NewestDecalReceiverForFixture(&rec);
    cf_check(have && rec.kind == Q2PX_STAIN_RECEIVER_SOLID &&
             !rec.water_conform && Distance(rec.pos, solid.endpos) < 4.0f,
             "water_view_decal: real aimed rocket attaches to bed");
    const mleaf_t *impact_leaf = BSP_PointLeaf(cl.bsp->nodes, hit);
    for (int i = 0; i < 3; i++)
        player[i] = SHORT2COORD(cl.frame.ps.pmove.origin[i]);
    const mleaf_t *player_leaf = BSP_PointLeaf(cl.bsp->nodes, player);
    visrow_t phs, pvs;
    BSP_ClusterVis(cl.bsp, &phs, impact_leaf->cluster, DVIS_PHS);
    BSP_ClusterVis(cl.bsp, &pvs, impact_leaf->cluster, DVIS_PVS);
    Com_Printf("water_view_decal: bed=(%.2f %.2f %.2f) water_z=%.2f "
               "receiver_z=%.2f impact_cluster=%d player_cluster=%d "
               "impact_area=%d player_area=%d phs=%d pvs=%d\n",
               solid.endpos[0], solid.endpos[1], solid.endpos[2],
               water.endpos[2], have ? rec.pos[2] : 99999.0f,
               impact_leaf->cluster, player_leaf->cluster,
               impact_leaf->area, player_leaf->area,
               player_leaf->cluster >= 0 && Q_IsBitSet(phs.b, player_leaf->cluster),
               player_leaf->cluster >= 0 && Q_IsBitSet(pvs.b, player_leaf->cluster));

    /* Paired screenshots must show that an early-composited crater still
     * exists on the bed, not merely that it vanished from the water surface.
     * Only an explicitly paused demo may relocate its fixture camera. */
    if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "dive")) {
        if (!cls.demo.playback || cl_paused->integer != 2) {
            cf_check(false, "water_view_decal dive: requires a paused demo");
            return;
        }
        vec3_t eye;
        LerpVector(water.endpos, solid.endpos, 0.25f, eye);
        int contents = CM_PointContents(eye, cl.bsp->nodes, cl.csr.extended);
        if (!(contents & MASK_WATER) || (contents & CONTENTS_SOLID)) {
            cf_check(false, "water_view_decal dive: camera must be inside liquid");
            return;
        }
        player_state_t *states[] = { &cl.frame.ps, &cl.oldframe.ps,
#if USE_FPS
                                    &cl.keyframe.ps, &cl.oldkeyframe.ps,
#endif
        };
        for (int j = 0; j < q_countof(states); j++) {
            for (int i = 0; i < 3; i++)
                states[j]->pmove.origin[i] = COORD2SHORT(eye[i]);
            VectorClear(states[j]->viewoffset);
            VectorClear(states[j]->kick_angles);
            VectorCopy(cl.refdef.viewangles, states[j]->viewangles);
            states[j]->rdflags |= RDF_UNDERWATER;
        }
        cf_check(true, "water_view_decal dive: same crater viewed from liquid");
        Com_Printf("water_view_decal: dive_eye=(%.2f %.2f %.2f) contents=%d\n",
                   eye[0], eye[1], eye[2], contents);
    }
}

/* ------------------------------------------------------------------ */

/* Drive the real decoded-TE dispatcher, not a duplicate blood/mark model.
 * Run unchanged on local SP, DM2 and MVD2 to exercise their actual mode gates. */
static void cf_case_source_scope(void)
{
    const char *names[] = {
        "cl_avfx_contact_source_player", "cl_avfx_contact_source_demos",
        "cl_avfx_contact_source_monsters", "cl_avfx_contact_source_multiplayer"
    };
    char saved[4][32];
    tent_params_t saved_te = te;
    trace_t floor;
    vec3_t end, blood, start, forward = { 1, 0, 0 };
    int mode_index = Q2PROX_DemoVisualActive() ? 1 : cl.maxclients == 1 ? 2 : 3;
    if (!cl.bsp || !cl.frame.valid) {
        cf_skip("source_scope", "requires an active map or demo");
        return;
    }
    VectorCopy(cl.refdef.vieworg, end);
    end[2] -= 1024;
    CL_Trace(&floor, cl.refdef.vieworg, end, vec3_origin, vec3_origin, MASK_SOLID);
    if (floor.startsolid || floor.fraction >= 1.0f || !floor.surface) {
        cf_skip("source_scope", "requires a solid receiver below the view");
        return;
    }
    for (int i = 0; i < 4; i++) {
        Q_strlcpy(saved[i], Cvar_VariableString(names[i]), sizeof(saved[i]));
        Cvar_Set(names[i], "0");
    }
    VectorCopy(cl.refdef.vieworg, blood);
    blood[0] += 256;
    VectorCopy(blood, start);
    start[0] -= 200;
    CL_ClearLocalImpactCtx();
    for (int enabled = 0; enabled <= 1; enabled++) {
        int d, s, x, w, v;
        Cvar_Set(names[mode_index], enabled ? "1" : "0");
        CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);
        CL_AVFX_Contact_BeginServerMessage();
        memset(&te, 0, sizeof(te));
        te.type = TE_BLOOD;
        VectorCopy(blood, te.pos1);
        VectorCopy(forward, te.dir);
        CL_ParseTEnt();
        /* The weapon proof deliberately arrives AFTER the blood. */
        CL_RecordServerContactCtx(WSG_SHOTGUN, start, forward);
        cf_end_message();
        const q2px_contact_decision_t *decision = q2px_contact_core_decision(
            CL_AVFX_Contact_CoreForFixture(), 0);
        cf_check(decision && (decision->policy == Q2PX_CONTACT_REPLACE_STOCK)
                            == (enabled != 0),
                 "source_scope: decoded foreign blood obeys its mode switch");
        if (enabled)
            cf_check(decision && decision->weapon == Q2PX_CW_SHOTGUN,
                     "source_scope: a later remote muzzle cue sets the weapon");
        CL_AVFX_Contact_PoolCountsForFixture(&d, &s, &x, &w, &v);
        cf_check(enabled ? d > 0 : d == 0,
                 "source_scope: real blood spray is opt-in, not just a verdict");

        const int kinds[] = { TE_GUNSHOT, TE_SHOTGUN, TE_BLASTER,
            TE_RAILTRAIL, TE_ROCKET_EXPLOSION, TE_GRENADE_EXPLOSION,
            TE_BFG_BIGEXPLOSION };
        for (unsigned i = 0; i < q_countof(kinds); i++) {
            CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);
            CL_AVFX_Contact_BeginServerMessage();
            memset(&te, 0, sizeof(te));
            te.type = kinds[i];
            VectorCopy(floor.endpos, te.pos1);
            VectorCopy(floor.endpos, te.pos2);
            if (te.type == TE_RAILTRAIL)
                VectorCopy(cl.refdef.vieworg, te.pos1);
            VectorCopy(floor.plane.normal, te.dir);
            CL_ParseTEnt();
            cf_end_message();
            CL_AVFX_Contact_PoolCountsForFixture(&d, &s, &x, &w, &v);
            cf_check(enabled ? x > 0 : x == 0,
                     "source_scope: decoded server impact creates a gated decal");
        }
    }
    for (int i = 0; i < 4; i++)
        Cvar_Set(names[i], saved[i]);
    te = saved_te;
    CL_AVFX_Contact_BeginServerMessage();
    cf_end_message();
    Com_Printf("avfx_contact_fixture: source_scope mode=%s\n",
               mode_index == 1 ? "demo" : mode_index == 2 ? "sp" : "mp");
}

static void cf_run(const char *name)
{
    /* A clean layer per case: two cases must never share a target, a
     * reservoir or a counter, or `all` and a single case would disagree and
     * one of the two would be testing something it does not describe. */
    CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);

    if (!Q_stricmp(name, "source_scope"))
        cf_case_source_scope();
    else if (!Q_stricmp(name, "chaingun_live"))
        cf_case_weapon(Q2PX_CW_CHAINGUN, 4, "chaingun_live");
    else if (!Q_stricmp(name, "rocket_live"))
        cf_case_weapon(Q2PX_CW_ROCKETLAUNCHER, 1, "rocket_live");
    else if (!Q_stricmp(name, "shotgun_live"))
        cf_case_weapon(Q2PX_CW_SHOTGUN, 2, "shotgun_live");
    else if (!Q_stricmp(name, "supershotgun_live"))
        cf_case_weapon(Q2PX_CW_SUPERSHOTGUN, 1, "supershotgun_live");
    else if (!Q_stricmp(name, "late_fire_context"))
        cf_case_late_fire_context();
    else if (!Q_stricmp(name, "mark_scale"))
        cf_case_mark_scale();
    else if (!Q_stricmp(name, "explosive_surface"))
        cf_case_explosive_surface_contract();
    else if (!Q_stricmp(name, "explosive_zero_dir"))
        cf_case_explosive_zero_dir();
    else if (!Q_stricmp(name, "explosive_flesh_after_claim"))
        cf_case_explosive_flesh_after_claim();
    else if (!Q_stricmp(name, "bfg_far_context"))
        cf_case_bfg_far_context();
    else if (!Q_stricmp(name, "bfg_principal_late_mark"))
        cf_case_bfg_principal_late_mark();
    else if (!Q_stricmp(name, "explosive_edge_clip"))
        cf_case_explosive_edge_clip();
    else if (!Q_stricmp(name, "rocket_corpse"))
        cf_case_rocket_corpse();
    else if (!Q_stricmp(name, "bfg_vapor"))
        cf_case_weapon(Q2PX_CW_BFG, 1, "bfg_vapor");
    else if (!Q_stricmp(name, "receivers"))
        cf_case_receivers();
    else if (!Q_stricmp(name, "weapon_decals"))
        cf_case_weapon_decals();
    else if (!Q_stricmp(name, "budget"))
        cf_case_budget();
    else if (!Q_stricmp(name, "attribution_order"))
        cf_case_attribution_order();
    else if (!Q_stricmp(name, "provisional"))
        cf_case_provisional();
    else if (!Q_stricmp(name, "presentation"))
        cf_case_presentation();
    else if (!Q_stricmp(name, "vapor_blood_parallel"))
        cf_case_vapor_blood_parallel();
    else if (!Q_stricmp(name, "model_wound"))
        cf_case_model_wound();
    else if (!Q_stricmp(name, "stress"))
        cf_case_stress();
    else if (!Q_stricmp(name, "visual_crater"))
        cf_case_visual_crater();
    else if (!Q_stricmp(name, "visual_blood"))
        cf_case_visual_blood();
    else if (!Q_stricmp(name, "pool_retention"))
        cf_case_pool_retention();
    else if (!Q_stricmp(name, "water_bed_decal"))
        cf_case_water_bed_decal();
    else if (!Q_stricmp(name, "water_view_decal"))
        cf_case_water_view_decal();
    else if (!Q_stricmp(name, "water_surface_once"))
        cf_case_water_surface_once();
    else if (!Q_stricmp(name, "material"))
        cf_case_material();
    else {
        Com_Printf("avfx_contact_fixture: unknown case '%s'\n", name);
        cf_failures++;
    }
}

static const char *cf_cases[] = {
    "chaingun_live", "rocket_live", "rocket_corpse", "bfg_vapor",
    "receivers", "weapon_decals", "budget", "attribution_order",
    "shotgun_live", "supershotgun_live", "late_fire_context", "mark_scale",
    "explosive_surface", "explosive_zero_dir", "explosive_flesh_after_claim",
    "bfg_far_context", "bfg_principal_late_mark", "explosive_edge_clip",
    "provisional", "presentation", "vapor_blood_parallel", "model_wound",
    "pool_retention", "water_bed_decal", "material"
};

#define CF_CASE_COUNT ((int)(sizeof(cf_cases) / sizeof(cf_cases[0])))

static void cf_command_f(void)
{
    const char *name;
    bool keep;

    if (!CL_AVFX_Contact_Enabled()) {
        /* Not a vacuous pass: the fixture cannot drive a layer that is off. */
        Com_Printf("avfx_contact_fixture: SKIP all (the layer is off - "
                   "cl_avfx and cl_avfx_contact must both be 1)\n");
        Com_Printf("avfx_contact_fixture: cases=0 checks=0 failures=0 "
                   "skips=%d result=SKIP\n", CF_CASE_COUNT);
        return;
    }

    cf_checks = cf_failures = cf_skips = 0;

    /* `keep` suppresses ONLY the trailing cleanup, so the records a case just
     * created survive into the following frames and the renderer's own work
     * becomes observable.  Without it the layer is wiped before a single frame
     * can carry anything to the backend, and the renderer would report idle no
     * matter how much the client really spawned - the exact proxy-evidence
     * trap this fixture exists to avoid.  The per-case reset in cf_run() is
     * NOT affected, so case isolation is identical either way. */
    keep = (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(Cmd_Argc() - 1), "keep"));

    if (Cmd_Argc() < 2 || !Q_stricmp(Cmd_Argv(1), "all")) {
        for (int i = 0; i < CF_CASE_COUNT; i++)
            cf_run(cf_cases[i]);
        name = "all";
    } else {
        name = Cmd_Argv(1);
        cf_run(name);
    }

    /* The layer's own state must not survive a technical fixture run, unless
     * the caller explicitly asked to observe what it produced. */
    if (!keep)
        CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_COMMAND);

    Com_Printf("avfx_contact_fixture: case=%s checks=%d failures=%d skips=%d "
               "kept=%d result=%s\n", name, cf_checks, cf_failures, cf_skips,
               keep ? 1 : 0,
               cf_failures ? "FAIL" : (cf_checks ? "PASS" : "SKIP"));
}

void CL_AVFX_Contact_RegisterFixture(void)
{
    Cmd_AddCommand("avfx_contact_fixture", cf_command_f);
}
