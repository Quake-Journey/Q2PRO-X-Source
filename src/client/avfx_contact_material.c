/*
 * avfx_contact_material.c -- Q2PRO-X 1.6 AVFX Player Contact Effects actor
 * material / biology registry (PO dispatch 2026-08-28, section E).
 *
 * See avfx_contact_material.h.  Every entry below is keyed by the EXACT
 * normalized model path the local game DLL assigns (src/game/m_*.c,
 * g_misc.c, g_turret.c, p_client.c) and carries the game-source evidence its
 * class was decided from: the gib model types thrown by the monster's die
 * function (GIB_ORGANIC vs GIB_METALLIC) and whether the body explodes
 * (BecomeExplosion1 / BossExplode) or persists as a corpse.  Server TE_BLOOD
 * is NOT evidence: g_combat.c:495 emits it for every SVF_MONSTER.  The refresh
 * death-frame table (src/refresh/avfx_contact.c cc_death_table) describes an
 * animation pose only and is never treated as proof of tissue.
 *
 * Full audit with per-entry justification:
 *   doc/research/research_2026-08-28_q2prox_1_6_contact_actor_material_audit.md
 */

#include "avfx_contact_material.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Policy shorthands.  One line per entry so the static checker can     */
/* parse the table; the class name is the FIRST field of every policy.  */
/* ------------------------------------------------------------------ */

#define ORGANIC     Q2PX_CONTACT_MATERIAL_ORGANIC
#define MECHANICAL  Q2PX_CONTACT_MATERIAL_MECHANICAL
#define MIXED       Q2PX_CONTACT_MATERIAL_MIXED

/* { path, evidence, { class, blood, debris, wounds, stains, reservoir, release } } */
static const q2px_contact_material_entry_t k_registry[] = {
    /* ---- ORGANIC: die() throws only GIB_ORGANIC gibs, corpse persists ---- */
    { "models/monsters/soldier/tris.md2",  "m_soldier.c soldier_die: sm_meat/chest/head2 GIB_ORGANIC; soldier_dead corpse",           { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/infantry/tris.md2", "m_infantry.c infantry_die: bone/sm_meat/head2 GIB_ORGANIC; also g_turret.c turret_driver", { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/gunner/tris.md2",   "m_gunner.c gunner_die: bone/sm_meat/head2 GIB_ORGANIC; gunner_dead corpse",                { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/gladiatr/tris.md2", "m_gladiator.c gladiator_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                      { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/parasite/tris.md2", "m_parasite.c parasite_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                        { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/flipper/tris.md2",  "m_flipper.c flipper_die: bone/sm_meat GIB_ORGANIC; corpse",                                { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/berserk/tris.md2",  "m_berserk.c berserk_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                          { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/mutant/tris.md2",   "m_mutant.c mutant_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                            { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/brain/tris.md2",    "m_brain.c brain_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                              { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/medic/tris.md2",    "m_medic.c medic_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                              { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/bitch/tris.md2",    "m_chick.c chick_die (Iron Maiden): bone/sm_meat/head2 GIB_ORGANIC; corpse",                { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/chick/tris.md2",    "death-table alias of bitch (no game path uses it); same Iron Maiden evidence",              { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/monsters/insane/tris.md2",   "m_insane.c insane_die: bone/sm_meat/head2 GIB_ORGANIC; corpse",                            { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "players/male/tris.md2",             "p_client.c player_die: sm_meat GIB_ORGANIC + ThrowClientHead; m_actor.c misc_actor",         { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "players/female/tris.md2",           "p_client.c player_die: sm_meat GIB_ORGANIC + ThrowClientHead",                              { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "players/cyborg/tris.md2",           "p_client.c player_die: sm_meat GIB_ORGANIC + ThrowClientHead (stock player skin set)",      { ORGANIC, 1.00f, 0.00f, true,  true,  true,  true  } },
    { "models/deadbods/dude/tris.md2",     "g_misc.c misc_deadsoldier_die: sm_meat/head2 GIB_ORGANIC; static corpse prop, no death pose", { ORGANIC, 1.00f, 0.00f, true,  true,  false, false } },

    /* ---- MECHANICAL: die() is BecomeExplosion1 with NO gib of any kind ---- */
    { "models/monsters/flyer/tris.md2",    "m_flyer.c flyer_die: BecomeExplosion1 only, no ThrowGib; flying drone",                    { MECHANICAL, 0.00f, 1.00f, false, false, false, false } },
    { "models/monsters/float/tris.md2",    "m_float.c floater_die: BecomeExplosion1 only, no ThrowGib; flying drone",                  { MECHANICAL, 0.00f, 1.00f, false, false, false, false } },
    { "models/monsters/commandr/head/tris.md2", "g_items.c item_commander_head pickup: the Tank Commander gear head (m_tank.c ThrowHead gear GIB_METALLIC); an item, never SVF_MONSTER", { MECHANICAL, 0.00f, 1.00f, false, false, false, false } },

    /* ---- MIXED: GIB_ORGANIC and GIB_METALLIC gibs from the same body ---- */
    { "models/monsters/tank/tris.md2",     "m_tank.c tank_die: 1 sm_meat + chest GIB_ORGANIC, 4 sm_metal + gear head GIB_METALLIC; tank_dead corpse (Tank Commander = skin)", { MIXED, 0.50f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/boss1/tris.md2",    "m_supertank.c BossExplode: 4 sm_meat + chest GIB_ORGANIC, 8 sm_metal + gear GIB_METALLIC; supertank_dead corpse", { MIXED, 0.35f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/boss2/tris.md2",    "m_boss2.c death move ends in BossExplode (mixed gibs); boss2_dead corpse persists",        { MIXED, 0.35f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/boss3/jorg/tris.md2", "m_boss31.c jorg death move: MakronToss + BossExplode (mixed gibs); body persists",       { MIXED, 0.35f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/jorg/tris.md2",     "death-table alias of boss3/jorg (no game path uses it); same Jorg evidence",                { MIXED, 0.35f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/boss3/rider/tris.md2", "m_boss32.c makron_die: 1 sm_meat GIB_ORGANIC, 4 sm_metal + gear head GIB_METALLIC; makron_dead corpse; also boss3_stand + Jorg modelindex2", { MIXED, 0.35f, 1.00f, true,  true,  true,  true  } },
    { "models/monsters/hover/tris.md2",    "m_hover.c hover_die: gib = bone/sm_meat GIB_ORGANIC on overkill only, regular death = hover_deadthink BecomeExplosion1 (no corpse); flying drone - PO 2026-08-28: flying drones never bleed", { MECHANICAL, 0.00f, 1.00f, false, false, false, false } },
    { "models/monsters/commandr/tris.md2", "g_misc.c monster_commander_body: Tank Commander body prop, FL_GODMODE, not SVF_MONSTER (server sends sparks); tank family", { MIXED, 0.50f, 1.00f, false, false, false, false } },
};

#undef ORGANIC
#undef MECHANICAL
#undef MIXED

#define K_REGISTRY_COUNT ((int)(sizeof(k_registry) / sizeof(k_registry[0])))

/* ------------------------------------------------------------------ */
/* Normalization.                                                      */
/* ------------------------------------------------------------------ */

static char lower_ascii(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

size_t q2px_contact_material_normalize(const char *model_path, char *out,
                                       size_t out_size)
{
    size_t n = 0;
    const char *p = model_path;

    if (!out || out_size == 0)
        return 0;
    out[0] = '\0';
    if (!p)
        return 0;

    /* Leading "./" and "/" carry no identity. */
    for (;;) {
        if (p[0] == '.' && (p[1] == '/' || p[1] == '\\'))
            p += 2;
        else if (p[0] == '/' || p[0] == '\\')
            p += 1;
        else
            break;
    }

    for (; *p; p++) {
        char c = *p;
        if (c == '\\')
            c = '/';
        c = lower_ascii(c);
        if (n + 1 >= out_size) {
            out[0] = '\0';
            return 0;           /* does not fit: never a partial key */
        }
        out[n++] = c;
    }
    out[n] = '\0';
    return n;
}

/* ------------------------------------------------------------------ */
/* Registry.                                                           */
/* ------------------------------------------------------------------ */

const q2px_contact_material_entry_t *
q2px_contact_material_lookup(const char *model_path)
{
    char key[Q2PX_CONTACT_MATERIAL_PATH_MAX];
    int i;

    if (!q2px_contact_material_normalize(model_path, key, sizeof(key)))
        return NULL;
    for (i = 0; i < K_REGISTRY_COUNT; i++) {
        if (!strcmp(key, k_registry[i].path))
            return &k_registry[i];
    }
    return NULL;
}

q2px_contact_material_policy_t q2px_contact_material_player(void)
{
    q2px_contact_material_policy_t m;

    memset(&m, 0, sizeof(m));
    m.cls = Q2PX_CONTACT_MATERIAL_ORGANIC;
    m.blood = 1.0f;
    m.debris = 0.0f;
    m.wounds = true;
    m.stains = true;
    m.reservoir = true;
    m.release = true;
    return m;
}

q2px_contact_material_policy_t q2px_contact_material_unknown(void)
{
    return q2px_contact_material_effective(NULL);
}

int q2px_contact_material_entry_count(void)
{
    return K_REGISTRY_COUNT;
}

const q2px_contact_material_entry_t *q2px_contact_material_entry(int index)
{
    if (index < 0 || index >= K_REGISTRY_COUNT)
        return NULL;
    return &k_registry[index];
}

const char *q2px_contact_material_class_name(q2px_contact_material_class_t cls)
{
    switch (cls) {
    case Q2PX_CONTACT_MATERIAL_ORGANIC:    return "organic";
    case Q2PX_CONTACT_MATERIAL_MECHANICAL: return "mechanical";
    case Q2PX_CONTACT_MATERIAL_MIXED:      return "mixed";
    case Q2PX_CONTACT_MATERIAL_UNKNOWN:
    default:                               return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Per-entity classification cache.                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    bool     valid;
    uint32_t model_id;
    uint32_t generation;
    uint32_t epoch;
    q2px_contact_material_policy_t policy;
} material_cache_slot_t;

static material_cache_slot_t k_cache[Q2PX_CONTACT_MATERIAL_CACHE_SLOTS];

void q2px_contact_material_cache_reset(void)
{
    memset(k_cache, 0, sizeof(k_cache));
}

static q2px_contact_material_policy_t
material_resolve(const char *model_path, bool is_player)
{
    const q2px_contact_material_entry_t *e;

    if (is_player) {
        /* The existing player identity path: never a registry lookup. */
        q2px_contact_material_policy_t p = q2px_contact_material_player();
        return q2px_contact_material_effective(&p);
    }
    e = q2px_contact_material_lookup(model_path);
    return q2px_contact_material_effective(e ? &e->policy : NULL);
}

bool q2px_contact_material_classify(int entity_number, uint32_t model_id,
                                    uint32_t generation, uint32_t epoch,
                                    const char *model_path, bool is_player,
                                    q2px_contact_material_policy_t *out)
{
    material_cache_slot_t *slot;

    if (!out)
        return false;

    if (entity_number < 0
        || entity_number >= Q2PX_CONTACT_MATERIAL_CACHE_SLOTS
        || model_id == 0) {
        *out = material_resolve(model_path, is_player);
        return false;
    }

    slot = &k_cache[entity_number];
    /* The key is the full identity: a model change, a slot reuse (generation)
     * or a new world (epoch) each invalidate the cached class. */
    if (slot->valid && slot->model_id == model_id
        && slot->generation == generation && slot->epoch == epoch) {
        *out = slot->policy;
        return true;
    }

    slot->valid = true;
    slot->model_id = model_id;
    slot->generation = generation;
    slot->epoch = epoch;
    slot->policy = material_resolve(model_path, is_player);
    *out = slot->policy;
    return false;
}
