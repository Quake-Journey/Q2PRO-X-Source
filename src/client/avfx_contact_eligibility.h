/*
Q2PRO-X 1.6 PCE-1 - the ONE actor / wound eligibility contract shared by the
Contact adapter (collection, wound creation, expiration, submission) and by
the refresh wound owner check.  Engine-free so the freeze/triangle fixture
proves the shipped predicates (Codex review 2026-08-29 sections 1.4 / 1.5).

The bit values are copied here on purpose; every consumer that has the real
shared.h / refresh.h values static-asserts equality (see avfx_contact.c and
mesh.c), so a drift is a compile error, not a silent divergence.
*/
#ifndef AVFX_CONTACT_ELIGIBILITY_H
#define AVFX_CONTACT_ELIGIBILITY_H

#include <stdint.h>
#include <stdbool.h>

/* shared.h: EF_ROTATE BIT(0), RF_GLOW BIT(9), RF_TRANSLUCENT BIT(5),
 * RF_SHELL_RED/GREEN/BLUE BIT(10..12), DOUBLE 16, HALF_DAM 17, LITE_GREEN 19. */
#define Q2PX_ELIG_EF_ROTATE        0x00000001u
#define Q2PX_ELIG_RF_GLOW          0x00000200u
#define Q2PX_ELIG_RF_TRANSLUCENT   0x00000020u
#define Q2PX_ELIG_RF_SHELL_MASK    0x000B1C00u   /* RED|GREEN|BLUE|DOUBLE|HALF_DAM|LITE_GREEN */
/* refresh.h RF_VIS_* companions: SHELL 34, ADDITIVE 35, TINT 36, COMBINED 37,
 * EMIT_COMBINED 38, FUSED_OVER 39, PART_TINT 43. */
#define Q2PX_ELIG_RF_VIS_SYNTHETIC_MASK \
    ((1ull << 34) | (1ull << 35) | (1ull << 36) | (1ull << 37) | (1ull << 38) \
     | (1ull << 39) | (1ull << 43))

/* Material classes mirror q2px_contact_material_class_t: UNKNOWN 0, ORGANIC 1,
 * MECHANICAL 2 (asserted by the adapter). */
#define Q2PX_ELIG_MATERIAL_UNKNOWN    0
#define Q2PX_ELIG_MATERIAL_ORGANIC    1
#define Q2PX_ELIG_MATERIAL_MECHANICAL 2
#define Q2PX_ELIG_MATERIAL_MIXED      3

/* A pickup is never a body: every item SpawnItem places or drops carries
 * RF_GLOW (g_items.c), rotating ones additionally EF_ROTATE.  Health packs do
 * not rotate, so EF_ROTATE alone missed them (PO videos 2026-08-29 00:29). */
static inline bool q2px_contact_entity_is_pickup(uint32_t effects,
                                                 uint32_t renderfx)
{
    return (effects & Q2PX_ELIG_EF_ROTATE) || (renderfx & Q2PX_ELIG_RF_GLOW);
}

/* May this entity be a Contact actor at all (collection)? */
static inline bool q2px_contact_actor_eligible(bool has_model,
                                               uint32_t effects,
                                               uint32_t renderfx)
{
    if (!has_model)
        return false;
    return !q2px_contact_entity_is_pickup(effects, renderfx);
}

/* May a MODEL WOUND exist on this actor (creation and revalidation)?  The
 * material veto is part of the contract: a MECHANICAL body never carries a
 * wound.  UNKNOWN / MIXED keep the accepted transient response (the registry
 * policy decides the rest); the pickup exclusion above is what stops wounds
 * on items. */
static inline bool q2px_contact_wound_host_eligible(bool has_model,
                                                    uint32_t effects,
                                                    uint32_t renderfx,
                                                    int material_class)
{
    if (!q2px_contact_actor_eligible(has_model, effects, renderfx))
        return false;
    return material_class != Q2PX_ELIG_MATERIAL_MECHANICAL;
}

/* Is an EXISTING wound record still valid against the entity as it is now?
 * Generation and model identity remain hard checks; the host must also still
 * be an eligible wound host. */
static inline bool q2px_contact_wound_record_valid(uint32_t rec_generation,
                                                   uint32_t rec_model_id,
                                                   uint32_t cur_generation,
                                                   uint32_t cur_model_id,
                                                   uint32_t cur_effects,
                                                   uint32_t cur_renderfx,
                                                   int cur_material_class)
{
    if (rec_generation != cur_generation)
        return false;
    if (!cur_model_id || rec_model_id != cur_model_id)
        return false;
    return q2px_contact_wound_host_eligible(true, cur_effects, cur_renderfx,
                                            cur_material_class);
}

/* Renderer side: may THIS submitted render entity draw the wounds of the
 * actor it names?  Only the physical base draw: never a highlight, shell,
 * additive, part-tint, fold companion or reflection copy. */
static inline bool q2px_contact_wound_owner_accept(uint64_t render_flags,
                                                   int contact_entnum)
{
    if (contact_entnum <= 0)
        return false;
    if (render_flags & Q2PX_ELIG_RF_VIS_SYNTHETIC_MASK)
        return false;
    if (render_flags & Q2PX_ELIG_RF_SHELL_MASK)
        return false;
    return true;
}

/* Exactly-once bookkeeping per (entity, view generation): the first accepted
 * draw of an entity in a view wins, every later one is a duplicate.  Keyed
 * per entity (MAX_EDICTS mirror), so interleaved actors cannot reset each
 * other's claim. */
#define Q2PX_ELIG_MAX_ENTITIES 8192
typedef struct {
    unsigned view_generation;
    unsigned claimed_view[Q2PX_ELIG_MAX_ENTITIES];   /* view that claimed the entity */
    unsigned duplicates;
    unsigned accepted;
} q2px_contact_wound_owner_state_t;

static inline bool q2px_contact_wound_owner_claim(
    q2px_contact_wound_owner_state_t *st, int contact_entnum,
    uint64_t render_flags, unsigned view_generation)
{
    if (!q2px_contact_wound_owner_accept(render_flags, contact_entnum))
        return false;
    if (contact_entnum >= Q2PX_ELIG_MAX_ENTITIES)
        return false;
    if (st->claimed_view[contact_entnum] == view_generation) {
        st->duplicates++;
        return false;
    }
    st->claimed_view[contact_entnum] = view_generation;
    st->accepted++;
    return true;
}

#endif /* AVFX_CONTACT_ELIGIBILITY_H */
