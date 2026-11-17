// model_group.c — semantic model group of a received entity for the
// gl_modulate_group_* intensity factors.
//
// Classified from the RECEIVED state (model index + frame) before any visual
// substitution (player/skin overrides, monster variants, MD5, frame remaps).
// Model identity is cached per model index when configstrings change; per
// entity only an enum lookup and a bounded frame-interval check run.

#include "model_group.h"
#include "model_group_registry.h"
#include "vis_items.h"

static uint8_t mg_actor_of[MAX_MODELS];   // registry index + 1, 0 = not an actor

static const char *const mg_names[MODEL_GROUP_COUNT] = {
    "none", "players", "player_corpses", "monsters", "monster_corpses", "weapons",
    "viewweapon", "armor", "health", "ammo", "powerups", "keys"
};

const char *CL_ModelGroup_Name(model_group_t group)
{
    return (unsigned)group < MODEL_GROUP_COUNT ? mg_names[group] : "?";
}

static void mg_cache_model(int i)
{
    if (i < 1 || i >= MAX_MODELS)
        return;
    mg_actor_of[i] = 0;
    if (i < cl.csr.max_models)
        mg_actor_of[i] = MG_ActorFromPath(cl.configstrings[cl.csr.models + i]);
}

void CL_ModelGroup_BuildCache(void)
{
    memset(mg_actor_of, 0, sizeof(mg_actor_of));
    for (int i = 1; i < cl.csr.max_models && i < MAX_MODELS; i++)
        mg_cache_model(i);
}

void CL_ModelGroup_UpdateModel(int modelindex)
{
    mg_cache_model(modelindex);
}

/* Item groups reuse the cached highlight identities (independent of whether
 * highlighting is enabled).  Projectiles are not in that table. */
static model_group_t mg_item_group(vis_item_class_t cls)
{
    if (cls >= VI_HEALTH_SMALL && cls <= VI_HEALTH_MEGA)
        return MODEL_GROUP_HEALTH;
    if (cls >= VI_ARMOR_SHARD && cls <= VI_ARMOR_SHIELD)
        return MODEL_GROUP_ARMOR;
    if (cls >= VI_WEAPON_SHOTGUN && cls <= VI_WEAPON_BFG)
        return MODEL_GROUP_WEAPONS;
    if (cls == VI_AMMO)
        return MODEL_GROUP_AMMO;
    if (cls == VI_POWERUP)
        return MODEL_GROUP_POWERUPS;
    if (cls == VI_KEY)
        return MODEL_GROUP_KEYS;
    return MODEL_GROUP_NONE;
}

model_group_t CL_ModelGroup_Classify(const centity_state_t *s)
{
    int index = s->modelindex;

    /* Every player-model entity, body-queue copies (numbers above
     * maxclients) included, by its received pose. */
    if (index == MODELINDEX_PLAYER)
        return MG_PlayerFrameDead(s->frame) ? MODEL_GROUP_PLAYER_CORPSES : MODEL_GROUP_PLAYERS;
    if (index < 1 || index >= MAX_MODELS)
        return MODEL_GROUP_NONE;
    if (mg_actor_of[index])
        return MG_ActorFrameDead(mg_actor_of[index], s->frame)
            ? MODEL_GROUP_MONSTER_CORPSES : MODEL_GROUP_MONSTERS;
    return mg_item_group(VI_Classify(index));
}

/* Read-only: the group each entity of the current snapshot receives. */
static void CL_ModelGroups_f(void)
{
    int counts[MODEL_GROUP_COUNT] = { 0 };

    if (cls.state != ca_active) {
        Com_Printf("Model groups: no snapshot (not in a game or demo).\n");
        return;
    }
    Com_Printf("Model groups of the current snapshot (maxclients %d; entity, model, frame -> group):\n",
               cl.maxclients);
    for (int pnum = 0; pnum < cl.frame.numEntities; pnum++) {
        const centity_state_t *s = &cl.entityStates[(cl.frame.firstEntity + pnum) & PARSE_ENTITIES_MASK];
        model_group_t group = CL_ModelGroup_Classify(s);

        counts[group]++;
        if (group == MODEL_GROUP_NONE)
            continue;
        Com_Printf("  %4d  %-40s %4d -> %s\n", s->number,
                   s->modelindex == MODELINDEX_PLAYER ? "(player model)"
                   : cl.configstrings[cl.csr.models + s->modelindex],
                   s->frame, CL_ModelGroup_Name(group));
    }
    Com_Printf("Totals:");
    for (int i = 0; i < MODEL_GROUP_COUNT; i++)
        if (counts[i])
            Com_Printf(" %s %d", CL_ModelGroup_Name(i), counts[i]);
    Com_Printf("\n");

    /* What the renderer was actually handed last frame (linked models,
     * shells and highlight copies included), by the group they carry. */
    extern int      r_numentities;
    extern entity_t r_entities[];
    memset(counts, 0, sizeof(counts));
    for (int i = 0; i < r_numentities; i++)
        if (r_entities[i].model_group < MODEL_GROUP_COUNT)
            counts[r_entities[i].model_group]++;
    Com_Printf("Submitted last frame:");
    for (int i = 0; i < MODEL_GROUP_COUNT; i++)
        if (counts[i])
            Com_Printf(" %s %d", CL_ModelGroup_Name(i), counts[i]);
    Com_Printf("\n");
}

void CL_ModelGroup_Init(void)
{
    Cmd_AddCommand("cl_model_groups", CL_ModelGroups_f);
}

void CL_ModelGroup_Shutdown(void)
{
    Cmd_RemoveCommand("cl_model_groups");
}
