/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/
// world.c -- world query functions

#include "server.h"
#include "common/q2prox_snake_combat.h"

/*
=============================================================================

Q2PRO-X 1.5 — local-SP Snake Combat Proxy trace capability.

An Engaged Snake owns one bounded SVF_NOCLIENT server proxy so that ordinary
monster weapons and M_CheckAttack can target it without turning a decorative
creature into an obstacle for the player.  The proxy is therefore skipped by
EVERY ordinary trace, and admitted only when ALL of these hold:

  * the Q2PRO-X game DLL has declared a live local-SP combat session through
    the private Q2PX_SNAKE_COMBAT_API_V1 extension, and the ENGINE has
    re-validated that session (loopback, one client, not dedicated).  Without
    this latch a foreign game DLL that happened to set bit 12 on one of its
    own entities would silently make that entity invisible to traces;
  * `passedict`, or the owner of `passedict` (a monster-launched projectile),
    carries SVF_Q2PX_SNAKE_ATTACKER — a flag the game module sets only while
    that monster has a live Snake proxy target;
  * the requested content mask has ATTACK semantics: it contains
    CONTENTS_MONSTER and contains neither CONTENTS_PLAYERCLIP nor
    CONTENTS_MONSTERCLIP.  MASK_SHOT and the M_CheckAttack mask satisfy this;
    MASK_PLAYERSOLID and MASK_MONSTERSOLID — the movement masks — never do.

Player hitscan and player-owned projectiles use the same MASK_SHOT, but their
passedict/owner is a client and never carries the attacker flag, so they are
excluded by the second condition alone.

=============================================================================
*/

static bool sv_q2px_snake_session_active;

/* Validate an edict pointer coming from ->owner before reading its flags.  A
 * freed or reused slot can hold anything, and a wild read here would be a
 * crash in the middle of every trace in the game. */
static bool sv_q2px_edict_valid_(const edict_t *ent)
{
    if (!ent || !ge || !ge->edicts || ge->edict_size <= 0)
        return false;
    ptrdiff_t diff = (const byte *)ent - (const byte *)ge->edicts;
    if (diff < 0 || diff % ge->edict_size)
        return false;
    int num = (int)(diff / ge->edict_size);
    if (num < 0 || num >= ge->num_edicts)
        return false;
    return ent->inuse != 0;
}

static bool sv_q2px_snake_trace_capability_(const edict_t *passedict,
                                            int contentmask)
{
    if (!sv_q2px_snake_session_active || !passedict)
        return false;
    /* Attack semantics, not movement semantics. */
    if (!(contentmask & CONTENTS_MONSTER))
        return false;
    if (contentmask & (CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP))
        return false;
    if (passedict->svflags & SVF_Q2PX_SNAKE_ATTACKER)
        return true;
    /* A monster-launched projectile carries the capability through its owner,
     * because stock projectile constructors set `owner` and some of them mark
     * the projectile itself SVF_DEADMONSTER (fire_blaster). */
    const edict_t *owner = passedict->owner;
    return sv_q2px_edict_valid_(owner)
        && (owner->svflags & SVF_Q2PX_SNAKE_ATTACKER) != 0;
}

/* Engine-side session latch, reached only through the private extension. */
bool SV_Q2PX_SnakeCombat_SetSession(bool active)
{
    if (!active) {
        sv_q2px_snake_session_active = false;
        return true;
    }
    /* Re-validate independently of what the game DLL believes: exactly one
     * client, that client on a loopback netchan, a running game server, and
     * not a dedicated server. */
    if (!svs.initialized || sv.state != ss_game || svs.maxclients != 1)
        return false;
    if (dedicated && dedicated->integer)
        return false;
    const client_t *cl = svs.client_pool;
    if (!cl || cl->state < cs_connected)
        return false;
    if (!NET_IsLocalAddress(&cl->netchan.remote_address))
        return false;
    sv_q2px_snake_session_active = true;
    return true;
}

bool SV_Q2PX_SnakeCombat_SessionActive(void)
{
    return sv_q2px_snake_session_active;
}

void SV_Q2PX_SnakeCombat_ClearSession(void)
{
    sv_q2px_snake_session_active = false;
}

/*
===============================================================================

ENTITY AREA CHECKING

FIXME: this use of "area" is different from the bsp file use
===============================================================================
*/

typedef struct areanode_s {
    int     axis;       // -1 = leaf node
    float   dist;
    struct areanode_s   *children[2];
    list_t  trigger_edicts;
    list_t  solid_edicts;
} areanode_t;

#define    AREA_DEPTH    4
#define    AREA_NODES    32

static areanode_t   sv_areanodes[AREA_NODES];
static int          sv_numareanodes;

static const vec_t  *area_mins, *area_maxs;
static edict_t      **area_list;
static int          area_count, area_maxcount;
static int          area_type;

/*
===============
SV_CreateAreaNode

Builds a uniformly subdivided tree for the given world size
===============
*/
static areanode_t *SV_CreateAreaNode(int depth, const vec3_t mins, const vec3_t maxs)
{
    areanode_t  *anode;
    vec3_t      size;
    vec3_t      mins1, maxs1, mins2, maxs2;

    anode = &sv_areanodes[sv_numareanodes];
    sv_numareanodes++;

    List_Init(&anode->trigger_edicts);
    List_Init(&anode->solid_edicts);

    if (depth == AREA_DEPTH) {
        anode->axis = -1;
        anode->children[0] = anode->children[1] = NULL;
        return anode;
    }

    VectorSubtract(maxs, mins, size);
    if (size[0] > size[1])
        anode->axis = 0;
    else
        anode->axis = 1;

    anode->dist = 0.5f * (maxs[anode->axis] + mins[anode->axis]);
    VectorCopy(mins, mins1);
    VectorCopy(mins, mins2);
    VectorCopy(maxs, maxs1);
    VectorCopy(maxs, maxs2);

    maxs1[anode->axis] = mins2[anode->axis] = anode->dist;

    anode->children[0] = SV_CreateAreaNode(depth + 1, mins2, maxs2);
    anode->children[1] = SV_CreateAreaNode(depth + 1, mins1, maxs1);

    return anode;
}

/*
===============
SV_ClearWorld

===============
*/
void SV_ClearWorld(void)
{
    /* A new world means new Snake identities.  Dropping the latch here makes a
     * map change / restart / disconnect a hard reset of the trace capability,
     * independent of whether the game module remembered to withdraw. */
    sv_q2px_snake_session_active = false;

    memset(sv_areanodes, 0, sizeof(sv_areanodes));
    sv_numareanodes = 0;

    if (sv.cm.cache) {
        const mmodel_t *cm = &sv.cm.cache->models[0];
        SV_CreateAreaNode(0, cm->mins, cm->maxs);
    }

    // make sure all entities are unlinked
    for (int i = 0; i < ge->max_edicts; i++) {
        edict_t *ent = EDICT_NUM(i);
        ent->area.next = ent->area.prev = NULL;
    }
}

/*
===============
SV_LinkEdict

General purpose routine shared between game DLL and MVD code.
Links entity to PVS leafs.
===============
*/
void SV_LinkEdict(const cm_t *cm, edict_t *ent)
{
    const mleaf_t   *leafs[MAX_TOTAL_ENT_LEAFS];
    int             clusters[MAX_TOTAL_ENT_LEAFS];
    int             i, j, area, num_leafs;
    const mnode_t   *topnode;

    // set the size
    VectorSubtract(ent->maxs, ent->mins, ent->size);

    // set the abs box
    if (ent->solid == SOLID_BSP && !VectorEmpty(ent->s.angles)) {
        // expand for rotation
        float   max, v;

        max = 0;
        for (i = 0; i < 3; i++) {
            v = fabsf(ent->mins[i]);
            if (v > max)
                max = v;
            v = fabsf(ent->maxs[i]);
            if (v > max)
                max = v;
        }
        for (i = 0; i < 3; i++) {
            ent->absmin[i] = ent->s.origin[i] - max;
            ent->absmax[i] = ent->s.origin[i] + max;
        }
    } else {
        // normal
        VectorAdd(ent->s.origin, ent->mins, ent->absmin);
        VectorAdd(ent->s.origin, ent->maxs, ent->absmax);
    }

    // because movement is clipped an epsilon away from an actual edge,
    // we must fully check even when bounding boxes don't quite touch
    ent->absmin[0] -= 1;
    ent->absmin[1] -= 1;
    ent->absmin[2] -= 1;
    ent->absmax[0] += 1;
    ent->absmax[1] += 1;
    ent->absmax[2] += 1;

// link to PVS leafs
    ent->num_clusters = 0;
    ent->areanum = 0;
    ent->areanum2 = 0;

    // get all leafs, including solids
    num_leafs = CM_BoxLeafs(cm, ent->absmin, ent->absmax,
                            leafs, q_countof(leafs), &topnode);

    // set areas
    for (i = 0; i < num_leafs; i++) {
        clusters[i] = leafs[i]->cluster;
        area = leafs[i]->area;
        if (area) {
            // doors may legally straggle two areas,
            // but nothing should evern need more than that
            if (ent->areanum && ent->areanum != area) {
                if (ent->areanum2 && ent->areanum2 != area && sv.state == ss_loading)
                    Com_DPrintf("Object touching 3 areas at %s\n", vtos(ent->absmin));
                ent->areanum2 = area;
            } else
                ent->areanum = area;
        }
    }

    if (num_leafs == q_countof(leafs)) {
        // assume we missed some leafs, and mark by headnode
        ent->num_clusters = -1;
        ent->headnode = CM_NumNode(cm, topnode);
    } else {
        ent->num_clusters = 0;
        for (i = 0; i < num_leafs; i++) {
            if (clusters[i] == -1)
                continue;        // not a visible leaf
            for (j = 0; j < i; j++)
                if (clusters[j] == clusters[i])
                    break;
            if (j == i) {
                if (ent->num_clusters == MAX_ENT_CLUSTERS) {
                    // assume we missed some leafs, and mark by headnode
                    ent->num_clusters = -1;
                    ent->headnode = CM_NumNode(cm, topnode);
                    break;
                }

                ent->clusternums[ent->num_clusters++] = clusters[i];
            }
        }
    }
}

void PF_UnlinkEdict(edict_t *ent)
{
    if (!ent)
        Com_Error(ERR_DROP, "%s: NULL", __func__);
    if (!ent->area.next)
        return;        // not linked in anywhere
    List_Remove(&ent->area);
    ent->area.next = ent->area.prev = NULL;
}

static uint32_t SV_PackSolid32(const edict_t *ent)
{
    uint32_t solid32;

    if (svs.csr.extended)
        solid32 = MSG_PackSolid32_Ver2(ent->mins, ent->maxs);
    else
        solid32 = MSG_PackSolid32_Ver1(ent->mins, ent->maxs);

    if (solid32 == PACKED_BSP)
        solid32 = 0;  // can happen in pathological case if z mins > maxs

#if USE_DEBUG
    if (developer->integer) {
        vec3_t mins, maxs;

        if (svs.csr.extended)
            MSG_UnpackSolid32_Ver2(solid32, mins, maxs);
        else
            MSG_UnpackSolid32_Ver1(solid32, mins, maxs);

        if (!VectorCompare(ent->mins, mins) || !VectorCompare(ent->maxs, maxs))
            Com_LPrintf(PRINT_DEVELOPER, "Bad mins/maxs on entity %d: %s %s\n",
                        NUM_FOR_EDICT(ent), vtos(ent->mins), vtos(ent->maxs));
    }
#endif

    return solid32;
}

void PF_LinkEdict(edict_t *ent)
{
    areanode_t *node;
    server_entity_t *sent;
    int entnum;
#if USE_FPS
    int i;
#endif

    if (!ent)
        Com_Error(ERR_DROP, "%s: NULL", __func__);

    if (ent->area.next)
        PF_UnlinkEdict(ent);     // unlink from old position

    if (ent == ge->edicts)
        return;        // don't add the world

    if (!ent->inuse) {
        Com_DPrintf("%s: entity %d is not in use\n", __func__, NUM_FOR_EDICT(ent));
        return;
    }

    if (!sv.cm.cache)
        return;

    entnum = NUM_FOR_EDICT(ent);
    sent = &sv.entities[entnum];

    // encode the size into the entity_state for client prediction
    switch (ent->solid) {
    case SOLID_BBOX:
        if ((ent->svflags & SVF_DEADMONSTER) || VectorCompare(ent->mins, ent->maxs)) {
            ent->s.solid = 0;
            sent->solid32 = 0;
        } else if (svs.csr.extended) {
            sent->solid32 = ent->s.solid = SV_PackSolid32(ent);
        } else {
            ent->s.solid = MSG_PackSolid16(ent->mins, ent->maxs);
            sent->solid32 = SV_PackSolid32(ent);
        }
        break;
    case SOLID_BSP:
        ent->s.solid = PACKED_BSP;      // a SOLID_BBOX will never create this value
        sent->solid32 = PACKED_BSP;     // FIXME: use 255?
        break;
    default:
        ent->s.solid = 0;
        sent->solid32 = 0;
        break;
    }

    SV_LinkEdict(&sv.cm, ent);

    // if first time, make sure old_origin is valid
    if (!ent->linkcount) {
        if (!(ent->s.renderfx & RF_BEAM))
            VectorCopy(ent->s.origin, ent->s.old_origin);
#if USE_FPS
        VectorCopy(ent->s.origin, sent->create_origin);
        sent->create_framenum = sv.framenum;
#endif
    }
    ent->linkcount++;

#if USE_FPS
    // save origin for later recovery
    i = sv.framenum & ENT_HISTORY_MASK;
    VectorCopy(ent->s.origin, sent->history[i].origin);
    sent->history[i].framenum = sv.framenum;
#endif

    if (ent->solid == SOLID_NOT)
        return;

// find the first node that the ent's box crosses
    node = sv_areanodes;
    while (1) {
        if (node->axis == -1)
            break;
        if (ent->absmin[node->axis] > node->dist)
            node = node->children[0];
        else if (ent->absmax[node->axis] < node->dist)
            node = node->children[1];
        else
            break;        // crosses the node
    }

    // link it in
    if (ent->solid == SOLID_TRIGGER)
        List_Append(&node->trigger_edicts, &ent->area);
    else
        List_Append(&node->solid_edicts, &ent->area);
}


/*
====================
SV_AreaEdicts_r

====================
*/
static void SV_AreaEdicts_r(areanode_t *node)
{
    list_t      *start;
    edict_t     *check;

    // touch linked edicts
    if (area_type == AREA_SOLID)
        start = &node->solid_edicts;
    else
        start = &node->trigger_edicts;

    LIST_FOR_EACH(edict_t, check, start, area) {
        if (check->solid == SOLID_NOT)
            continue;        // deactivated
        if (check->absmin[0] > area_maxs[0]
            || check->absmin[1] > area_maxs[1]
            || check->absmin[2] > area_maxs[2]
            || check->absmax[0] < area_mins[0]
            || check->absmax[1] < area_mins[1]
            || check->absmax[2] < area_mins[2])
            continue;        // not touching

        if (area_count == area_maxcount) {
            Com_WPrintf("SV_AreaEdicts: MAXCOUNT\n");
            return;
        }

        area_list[area_count] = check;
        area_count++;
    }

    if (node->axis == -1)
        return;        // terminal node

    // recurse down both sides
    if (area_maxs[node->axis] > node->dist)
        SV_AreaEdicts_r(node->children[0]);
    if (area_mins[node->axis] < node->dist)
        SV_AreaEdicts_r(node->children[1]);
}

/*
================
SV_AreaEdicts
================
*/
int SV_AreaEdicts(const vec3_t mins, const vec3_t maxs,
                  edict_t **list, int maxcount, int areatype)
{
    area_mins = mins;
    area_maxs = maxs;
    area_list = list;
    area_count = 0;
    area_maxcount = maxcount;
    area_type = areatype;

    SV_AreaEdicts_r(sv_areanodes);

    return area_count;
}


//===========================================================================

/*
================
SV_HullForEntity

Returns a headnode that can be used for testing or clipping an
object of mins/maxs size.
================
*/
static const mnode_t *SV_HullForEntity(const edict_t *ent, bool triggers)
{
    if (ent->solid == SOLID_BSP || (triggers && ent->solid == SOLID_TRIGGER)) {
        const bsp_t *bsp = sv.cm.cache;
        int i = ent->s.modelindex - 1;

        if (bsp) {
            // account for "hole" in configstring namespace
            if (i >= MODELINDEX_PLAYER && bsp->nummodels >= MODELINDEX_PLAYER)
                i--;

            // explicit hulls in the BSP model
            if (i > 0 && i < bsp->nummodels)
                return bsp->models[i].headnode;
        }

        if (ent->solid == SOLID_BSP)
            Com_Error(ERR_DROP, "%s: inline model %d out of range", __func__, i);
    }

    // create a temp hull from bounding box sizes
    return CM_HeadnodeForBox(ent->mins, ent->maxs);
}

/*
=============
SV_WorldNodes
=============
*/
static const mnode_t *SV_WorldNodes(void)
{
    return sv.cm.cache ? sv.cm.cache->nodes : NULL;
}

/*
=============
SV_PointContents
=============
*/
/* P1 2026-06-08 — SP water<->lava liquid swap, server/engine copy.  This is
 * the high-leverage point: gi.pointcontents() -> SV_PointContents(), so the
 * game DLL's watertype/waterlevel/liquid-damage all see the remapped liquid
 * automatically.  Byte-identical remap to the game/client copies; reads the
 * same client-registered cl_sp_mutate_* cvars from the shared in-process
 * table.  Gated local-SP only (deathmatch 0 && coop 0); no-op when off, so a
 * listen DM/coop server and remote MP are never affected. */
static int sv_q2prox_remap_liquid_contents(int contents)
{
    static cvar_t *dm, *cp, *w2l, *l2w;
    if (!dm)  dm  = Cvar_FindVar("deathmatch");
    if (!cp)  cp  = Cvar_FindVar("coop");
    if ((dm && dm->integer) || (cp && cp->integer))
        return contents;
    /* Resolve the client-owned cvars only for local SP. A dedicated server
     * never registers them, and a missed Cvar_FindVar walks the whole cvar
     * list case-insensitively: done here on every gi.pointcontents() it cost
     * 50-70 us per call on the OpenTDM-X operator VPS (two per Pmove). */
    if (!w2l) w2l = Cvar_FindVar("cl_sp_mutate_water_to_lava");
    if (!l2w) l2w = Cvar_FindVar("cl_sp_mutate_lava_to_water");
    int aw = (w2l && w2l->integer) ? 1 : 0;
    int al = (l2w && l2w->integer) ? 1 : 0;
    if (aw && al)
        return contents;                // conflict -> no-op
    if (aw && (contents & CONTENTS_WATER)) {
        contents &= ~CONTENTS_WATER;
        contents |= CONTENTS_LAVA;
    } else if (al && (contents & CONTENTS_LAVA)) {
        contents &= ~CONTENTS_LAVA;
        contents |= CONTENTS_WATER;
    }
    return contents;
}

int SV_PointContents(const vec3_t p)
{
    edict_t     *touch[MAX_EDICTS_OLD], *hit;
    int         i, num;
    int         contents;

    // get base contents from world
    contents = CM_PointContents(p, SV_WorldNodes(), svs.csr.extended);

    // or in contents from all the other entities
    num = SV_AreaEdicts(p, p, touch, q_countof(touch), AREA_SOLID);

    for (i = 0; i < num; i++) {
        hit = touch[i];

        /* Q2PRO-X: a Snake Combat Proxy is never part of the world's point
         * contents.  Its temporary BBOX hull carries CONTENTS_MONSTER, so
         * leaving it in would make gi.pointcontents() at the Snake's position
         * report a monster to unrelated stock code. */
        if (hit->svflags & SVF_Q2PX_SNAKE_PROXY)
            continue;

        // might intersect, so do an exact clip
        contents |= CM_TransformedPointContents(p, SV_HullForEntity(hit, false),
                                                hit->s.origin, hit->s.angles,
                                                svs.csr.extended);
    }

    return sv_q2prox_remap_liquid_contents(contents);
}

/*
====================
SV_ClipMoveToEntities
====================
*/
static void SV_ClipMoveToEntities(trace_t *tr,
                                  const vec3_t start, const vec3_t end,
                                  const vec3_t mins, const vec3_t maxs,
                                  edict_t *passedict, int contentmask,
                                  bool snake_proxy_capability)
{
    vec3_t      boxmins, boxmaxs;
    int         i, num;
    edict_t     *touchlist[MAX_EDICTS], *touch;
    trace_t     trace;

    // create the bounding box of the entire move
    for (i = 0; i < 3; i++) {
        if (end[i] > start[i]) {
            boxmins[i] = start[i] + mins[i] - 1;
            boxmaxs[i] = end[i] + maxs[i] + 1;
        } else {
            boxmins[i] = end[i] + mins[i] - 1;
            boxmaxs[i] = start[i] + maxs[i] + 1;
        }
    }

    num = SV_AreaEdicts(boxmins, boxmaxs, touchlist, q_countof(touchlist), AREA_SOLID);

    // be careful, it is possible to have an entity in this
    // list removed before we get to it (killtriggered)
    for (i = 0; i < num; i++) {
        touch = touchlist[i];
        if (touch->solid == SOLID_NOT)
            continue;
        if (tr->allsolid)
            return;
        if (passedict) {
            if (touch == passedict)
                continue;
            if (touch->owner == passedict)
                continue;    // don't clip against own missiles
            if (passedict->owner == touch)
                continue;    // don't clip against owner
        }

        if (!(contentmask & CONTENTS_DEADMONSTER)
            && (touch->svflags & SVF_DEADMONSTER))
            continue;

        /* Q2PRO-X: the ONE gate that decides whether an invisible Snake
         * Combat Proxy is part of this move.  Default is "skipped", so player
         * shots, player and monster movement and every generic trace behave
         * exactly as they did before this feature existed. */
        if ((touch->svflags & SVF_Q2PX_SNAKE_PROXY) && !snake_proxy_capability)
            continue;

        if (svs.csr.extended) {
            if (!(contentmask & CONTENTS_PROJECTILE)
                && (touch->svflags & SVF_PROJECTILE))
                continue;
            if (!(contentmask & CONTENTS_PLAYER)
                && (touch->svflags & SVF_PLAYER))
                continue;
        }

        // might intersect, so do an exact clip
        CM_TransformedBoxTrace(&trace, start, end, mins, maxs,
                               SV_HullForEntity(touch, false), contentmask,
                               touch->s.origin, touch->s.angles,
                               svs.csr.extended);

        CM_ClipEntity(tr, &trace, touch);
    }
}

/*
==================
SV_Trace

Moves the given mins/maxs volume through the world from start to end.
Passedict and edicts owned by passedict are explicitly not checked.
==================
*/
trace_t q_gameabi SV_Trace(const vec3_t start, const vec3_t mins,
                           const vec3_t maxs, const vec3_t end,
                           edict_t *passedict, int contentmask)
{
    trace_t     trace;

    if (!mins)
        mins = vec3_origin;
    if (!maxs)
        maxs = vec3_origin;

    // clip to world
    CM_BoxTrace(&trace, start, end, mins, maxs, SV_WorldNodes(), contentmask, svs.csr.extended);
    trace.ent = ge->edicts;
    if (trace.fraction == 0)
        return trace;   // blocked by the world

    // clip to other solid entities
    SV_ClipMoveToEntities(&trace, start, end, mins, maxs, passedict, contentmask,
                          sv_q2px_snake_trace_capability_(passedict, contentmask));
    return trace;
}

/*
==================
SV_Clip

Like SV_Trace(), but clip to specified entity only.
Can be used to clip to SOLID_TRIGGER by its BSP tree.
==================
*/
trace_t q_gameabi SV_Clip(const vec3_t start, const vec3_t mins,
                          const vec3_t maxs, const vec3_t end,
                          edict_t *clip, int contentmask)
{
    trace_t     trace;

    if (!mins)
        mins = vec3_origin;
    if (!maxs)
        maxs = vec3_origin;

    if (clip == ge->edicts)
        CM_BoxTrace(&trace, start, end, mins, maxs, SV_WorldNodes(), contentmask, svs.csr.extended);
    else
        CM_TransformedBoxTrace(&trace, start, end, mins, maxs,
                               SV_HullForEntity(clip, true), contentmask,
                               clip->s.origin, clip->s.angles,
                               svs.csr.extended);
    trace.ent = clip;
    return trace;
}
