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
// g_ai.c

#include "g_local.h"
#include "q2prox_sp_free_world.h"
#include "q2prox_sp_snake_combat.h"

static bool ai_checkattack(edict_t *self, float dist);

static bool     enemy_vis;
static int      enemy_range;
static float    enemy_yaw;

//============================================================================

/*
=================
AI_SetSightClient

Called once each frame to set level.sight_client to the
player to be checked for in findtarget.

If all clients are either dead or in notarget, sight_client
will be null.

In coop games, sight_client will cycle between the clients.
=================
*/
void AI_SetSightClient(void)
{
    edict_t *ent;
    int     start, check;

    if (level.sight_client == NULL)
        start = 1;
    else
        start = level.sight_client - g_edicts;

    check = start;
    while (1) {
        check++;
        if (check > game.maxclients)
            check = 1;
        ent = &g_edicts[check];
        if (ent->inuse && ent->health > 0 && !(ent->flags & FL_NOTARGET)) {
            level.sight_client = ent;
            return;     // got one
        }
        if (check == start) {
            level.sight_client = NULL;
            return;     // nobody to see
        }
    }
}

//============================================================================

/*
=============
ai_move

Move the specified distance at current facing.
This replaces the QC functions: ai_forward, ai_back, ai_pain, and ai_painforward
==============
*/
void ai_move(edict_t *self, float dist)
{
    M_walkmove(self, self->s.angles[YAW], dist);
}

/*
=============
ai_stand

Used for standing around and looking for players
Distance is for slight position adjustments needed by the animations
==============
*/
void ai_stand(edict_t *self, float dist)
{
    vec3_t  v;

    if (dist)
        M_walkmove(self, self->s.angles[YAW], dist);

    if (self->monsterinfo.aiflags & AI_STAND_GROUND) {
        if (self->enemy) {
            VectorSubtract(self->enemy->s.origin, self->s.origin, v);
            self->ideal_yaw = vectoyaw(v);
            if (self->s.angles[YAW] != self->ideal_yaw && self->monsterinfo.aiflags & AI_TEMP_STAND_GROUND) {
                self->monsterinfo.aiflags &= ~(AI_STAND_GROUND | AI_TEMP_STAND_GROUND);
                self->monsterinfo.run(self);
            }
            M_ChangeYaw(self);
            ai_checkattack(self, 0);
        } else
            FindTarget(self);
        return;
    }

    if (FindTarget(self))
        return;

    /* Free World: an idle monster with nothing scripted to do walks instead of
     * standing.  Stock parks it forever by setting pause_framenum to INT_MAX
     * when it has no movetarget; clearing that here hands it to the stock WALK
     * animation, whose ai_walk then steers below. */
    if (Q2PX_FreeWorld_ShouldWander(self))
        self->monsterinfo.pause_framenum = 0;

    if (level.framenum > self->monsterinfo.pause_framenum) {
        self->monsterinfo.walk(self);
        return;
    }

    if (!(self->spawnflags & 1) && (self->monsterinfo.idle) && (level.framenum > self->monsterinfo.idle_framenum)) {
        if (self->monsterinfo.idle_framenum) {
            self->monsterinfo.idle(self);
            self->monsterinfo.idle_framenum = level.framenum + (1 + random()) * 15 * BASE_FRAMERATE;
        } else {
            self->monsterinfo.idle_framenum = level.framenum + random() * 15 * BASE_FRAMERATE;
        }
    }
}

/*
=============
ai_walk

The monster is walking it's beat
=============
*/
void ai_walk(edict_t *self, float dist)
{
    /* Free World has no goal entity to move to, and M_MoveToGoal dereferences
     * one, so the wander does its own bounded stepping. */
    if (Q2PX_FreeWorld_ShouldWander(self)) {
        Q2PX_FreeWorld_Wander(self, dist);
        /* The step may have killed or freed it - see the wander's own note. */
        if (!self->inuse || self->health <= 0 || self->deadflag != DEAD_NO)
            return;
        FindTarget(self);
        return;
    }

    M_MoveToGoal(self, dist);

    // check for noticing a player
    if (FindTarget(self))
        return;

    if ((self->monsterinfo.search) && (level.framenum > self->monsterinfo.idle_framenum)) {
        if (self->monsterinfo.idle_framenum) {
            self->monsterinfo.search(self);
            self->monsterinfo.idle_framenum = level.framenum + (1 + random()) * 15 * BASE_FRAMERATE;
        } else {
            self->monsterinfo.idle_framenum = level.framenum + random() * 15 * BASE_FRAMERATE;
        }
    }
}

/*
=============
ai_charge

Turns towards target and advances
Use this call with a distance of 0 to replace ai_face
==============
*/

/* ==========================================================================
 * Q2PRO-X 1.5 — null-enemy sentinel for stock AI
 * ==========================================================================
 *
 * Stock ai_charge(), ai_run()'s noise-chain and M_CheckAttack() all read
 * `self->enemy->...` with no null check.  That is safe in stock, where the
 * only code that clears an enemy immediately follows it with stand() or
 * walk(); it is not safe once another subsystem can clear one - Snake combat
 * must scrub a proxy out of `enemy` the moment the proxy dies or the record
 * is retired, or a freed entity stays reachable from the AI graph.
 *
 * Rather than hunt every path that can break the invariant (two crash reports
 * so far, each from a different path), it is enforced here, at the point of
 * use, and every violation is COUNTED so the sentinel is a test signal and
 * not a silent papering-over.  `sv q2px_aiguard` prints the tally.
 */
static unsigned q2px_ai_null_enemy_hits;
static unsigned q2px_ai_null_enemy_sites;   /* bitmask of which sites fired */
static unsigned q2px_ai_think_skipped;      /* frame thinks refused after it */
/* Which entity the sentinel fired for, and when.  M_MoveFrame asks, because
 * the sentinel's promise - "must NOT be driven any further this frame" - was
 * being broken by the dispatcher one line later (CrashReport91). */
static const edict_t *q2px_ai_guarded_ent;
static int            q2px_ai_guarded_frame = -1;

#define Q2PX_AI_SITE_CHARGE     BIT(0)
#define Q2PX_AI_SITE_RUN_NOISE  BIT(1)
#define Q2PX_AI_SITE_CHECKATTACK BIT(2)
#define Q2PX_AI_SITE_STAND      BIT(3)
#define Q2PX_AI_SITE_FRAME_THINK BIT(4)     /* dispatcher, before a fire think */

/* True when this monster must NOT be driven any further this frame.  Puts it
 * back on its feet the way stock's own clear does, so the next think is an
 * ordinary stand/walk instead of a dereference of nothing. */
static bool q2px_ai_no_enemy(edict_t *self, unsigned site)
{
    /* A freed enemy is the same hazard as a null one: every per-monster fire
     * think reads enemy->s.origin and enemy->viewheight without asking. */
    if (self->enemy && !self->enemy->inuse)
        self->enemy = NULL;
    if (self->enemy)
        return false;
    q2px_ai_guarded_ent = self;
    q2px_ai_guarded_frame = level.framenum;
    q2px_ai_null_enemy_hits++;
    q2px_ai_null_enemy_sites |= site;
    /* Heal it exactly the way stock does when it drops an enemy. */
    self->monsterinfo.attack_state = AS_STRAIGHT;
    if (self->health > 0 && self->deadflag == DEAD_NO) {
        if (self->monsterinfo.stand)
            self->monsterinfo.stand(self);
        else if (self->monsterinfo.walk)
            self->monsterinfo.walk(self);
    }
    return true;
}

/* Did the sentinel fire for this monster on this frame?  If it did, the frame's
 * think belongs to a move the sentinel has just abandoned, and running it is
 * what killed CrashReport91. */
bool Q2PX_AiGuard_FiredFor(const edict_t *self)
{
    return self && self == q2px_ai_guarded_ent
        && q2px_ai_guarded_frame == level.framenum;
}

/* CrashReport93.  The aifunc itself can LOSE the enemy: ai_charge's walkmove
 * runs the touch chain, a touched teleporter KillBoxes its destination, the
 * KillBox kills a Snake proxy, and the proxy sweep clears this monster's
 * enemy — all between ai_charge's null check and the frame's fire think
 * (flyer_fire read enemy->s.origin of nothing).  The sentinel above cannot
 * see that window, so the dispatcher re-validates at the point of use: a
 * LIVE monster still in attack frames (AS_MELEE/AS_MISSILE) whose enemy is
 * gone is healed through the same counted sentinel, and the abandoned
 * move's think is refused exactly like the CrashReport91 skip. */
bool Q2PX_AiGuard_ThinkBlocked(edict_t *self)
{
    if (self->health <= 0 || self->deadflag != DEAD_NO)
        return false;               /* death moves legally run enemy-less */
    if (self->monsterinfo.attack_state != AS_MELEE
        && self->monsterinfo.attack_state != AS_MISSILE)
        return false;               /* idle/walk thinks never consume enemy */
    if (self->enemy && self->enemy->inuse)
        return false;
    /* Producer forensics (developer 1 only): WHO left this monster in attack
     * frames without an enemy is the open question of every report in this
     * family — print enough to identify the producer at the moment it fires. */
    gi.dprintf("q2px_aiguard: frame-think block on %s ent=%d frame=%d "
               "enemy=%s\n",
               self->classname ? self->classname : "?",
               (int)(self - g_edicts), self->s.frame,
               self->enemy ? "freed" : "null");
    return q2px_ai_no_enemy(self, Q2PX_AI_SITE_FRAME_THINK);
}

/* Fixture-only injection point for `sv q2px_aiguard_fixture intra`: arms a
 * one-shot enemy clear that fires INSIDE M_MoveFrame, after the aifunc and
 * before the frame think — the exact CrashReport93 window, which no console
 * command can otherwise reach.  Inert unless armed; never armed by game
 * code. */
static const edict_t *q2px_ai_intra_test_ent;

void Q2PX_AiGuard_ArmIntraNullTest(const edict_t *victim)
{
    q2px_ai_intra_test_ent = victim;
}

void Q2PX_AiGuard_IntraTestPoint(edict_t *self)
{
    if (self != q2px_ai_intra_test_ent)
        return;
    q2px_ai_intra_test_ent = NULL;
    self->enemy = NULL;
    self->oldenemy = NULL;
    self->goalentity = NULL;
    gi.cprintf(NULL, PRINT_HIGH,
               "[AIGFIX] intra-frame clear fired between aifunc and think "
               "on ent=%d\n", (int)(self - g_edicts));
}

void Q2PX_AiGuard_NoteThinkSkipped(void)
{
    q2px_ai_think_skipped++;
}

void Q2PX_AiGuard_Info(void)
{
    gi.cprintf(NULL, PRINT_HIGH,
               "AI null-enemy sentinel: %u hit%s%s%s%s%s%s\n",
               q2px_ai_null_enemy_hits,
               q2px_ai_null_enemy_hits == 1 ? "" : "s",
               q2px_ai_null_enemy_hits ? " at:" : " - the invariant held",
               (q2px_ai_null_enemy_sites & Q2PX_AI_SITE_CHARGE) ? " ai_charge" : "",
               (q2px_ai_null_enemy_sites & Q2PX_AI_SITE_RUN_NOISE) ? " ai_run/noise" : "",
               (q2px_ai_null_enemy_sites & Q2PX_AI_SITE_CHECKATTACK) ? " M_CheckAttack" : "",
               (q2px_ai_null_enemy_sites & Q2PX_AI_SITE_FRAME_THINK) ? " frame-think" : "");
    gi.cprintf(NULL, PRINT_HIGH,
               "  frame thinks refused after it: %u (an attack frame whose move "
               "the sentinel had already abandoned)\n", q2px_ai_think_skipped);
}

void Q2PX_AiGuard_Reset(void)
{
    q2px_ai_null_enemy_hits = 0;
    q2px_ai_null_enemy_sites = 0;
    q2px_ai_think_skipped = 0;
    q2px_ai_guarded_ent = NULL;
    q2px_ai_guarded_frame = -1;
}

void ai_charge(edict_t *self, float dist)
{
    vec3_t  v;

    /* CrashReport84 and CrashReport87 both died on the next line. */
    if (q2px_ai_no_enemy(self, Q2PX_AI_SITE_CHARGE))
        return;

    VectorSubtract(self->enemy->s.origin, self->s.origin, v);
    self->ideal_yaw = vectoyaw(v);
    M_ChangeYaw(self);

    if (dist)
        M_walkmove(self, self->s.angles[YAW], dist);
}

/*
=============
ai_turn

don't move, but turn towards ideal_yaw
Distance is for slight position adjustments needed by the animations
=============
*/
void ai_turn(edict_t *self, float dist)
{
    if (dist)
        M_walkmove(self, self->s.angles[YAW], dist);

    if (FindTarget(self))
        return;

    M_ChangeYaw(self);
}

/*

.enemy
Will be world if not currently angry at anyone.

.movetarget
The next path spot to walk toward.  If .enemy, ignore .movetarget.
When an enemy is killed, the monster will try to return to it's path.

.hunt_time
Set to time + something when the player is in sight, but movement straight for
him is blocked.  This causes the monster to use wall following code for
movement direction instead of sighting on the player.

.ideal_yaw
A yaw angle of the intended direction, which will be turned towards at up
to 45 deg / state.  If the enemy is in view and hunt_time is not active,
this will be the exact line towards the enemy.

.pausetime
A monster will leave it's stand state and head towards it's .movetarget when
time > .pausetime.

walkmove(angle, speed) primitive is all or nothing
*/

/*
=============
range

returns the range categorization of an entity relative to self
0   melee range, will become hostile even if back is turned
1   visibility and infront, or visibility and show hostile
2   infront and show hostile
3   only triggered by damage
=============
*/
int range(edict_t *self, edict_t *other)
{
    vec3_t  v;
    float   len;

    VectorSubtract(self->s.origin, other->s.origin, v);
    len = VectorLength(v);
    if (len < MELEE_DISTANCE)
        return RANGE_MELEE;
    if (len < 500)
        return RANGE_NEAR;
    if (len < 1000)
        return RANGE_MID;
    return RANGE_FAR;
}

/*
=============
visible

returns 1 if the entity is visible to self, even if not infront ()
=============
*/
bool visible(edict_t *self, edict_t *other)
{
    vec3_t  spot1;
    vec3_t  spot2;
    trace_t trace;

    VectorCopy(self->s.origin, spot1);
    spot1[2] += self->viewheight;
    VectorCopy(other->s.origin, spot2);
    spot2[2] += other->viewheight;
    trace = gi.trace(spot1, vec3_origin, vec3_origin, spot2, self, MASK_OPAQUE);

    if (trace.fraction == 1.0f)
        return true;
    return false;
}

/*
=============
infront

returns 1 if the entity is in front (in sight) of self
=============
*/
bool infront(edict_t *self, edict_t *other)
{
    vec3_t  vec;
    float   dot;
    vec3_t  forward;

    AngleVectors(self->s.angles, forward, NULL, NULL);
    VectorSubtract(other->s.origin, self->s.origin, vec);
    VectorNormalize(vec);
    dot = DotProduct(vec, forward);

    if (dot > 0.3f)
        return true;
    return false;
}

//============================================================================

static void HuntTarget(edict_t *self)
{
    vec3_t  vec;

    self->goalentity = self->enemy;
    if (self->monsterinfo.aiflags & AI_STAND_GROUND)
        self->monsterinfo.stand(self);
    else
        self->monsterinfo.run(self);
    VectorSubtract(self->enemy->s.origin, self->s.origin, vec);
    self->ideal_yaw = vectoyaw(vec);
    // wait a while before first attack
    if (!(self->monsterinfo.aiflags & AI_STAND_GROUND))
        AttackFinished(self, 1);
}

void FoundTarget(edict_t *self)
{
    // let other monsters see this monster for a while
    if (self->enemy->client) {
        level.sight_entity = self;
        level.sight_entity_framenum = level.framenum;
        level.sight_entity->light_level = 128;
    }

    self->show_hostile = level.framenum + 1 * BASE_FRAMERATE;   // wake up other monsters

    VectorCopy(self->enemy->s.origin, self->monsterinfo.last_sighting);
    self->monsterinfo.trail_framenum = level.framenum;

    if (!self->combattarget) {
        HuntTarget(self);
        return;
    }

    self->goalentity = self->movetarget = G_PickTarget(self->combattarget);
    if (!self->movetarget) {
        self->goalentity = self->movetarget = self->enemy;
        HuntTarget(self);
        gi.dprintf("%s at %s, combattarget %s not found\n", self->classname, vtos(self->s.origin), self->combattarget);
        return;
    }

    // clear out our combattarget, these are a one shot deal
    self->combattarget = NULL;
    self->monsterinfo.aiflags |= AI_COMBAT_POINT;

    // clear the targetname, that point is ours!
    self->movetarget->targetname = NULL;
    self->monsterinfo.pause_framenum = 0;

    // run for it
    self->monsterinfo.run(self);
}

/*
===========
FindTarget

Self is currently not attacking anything, so try to find a target

Returns TRUE if an enemy was sighted

When a player fires a missile, the point of impact becomes a fakeplayer so
that monsters that see the impact will respond as if they had seen the
player.

To avoid spending too much time, only a single client (or fakeclient) is
checked each frame.  This means multi player games will have slightly
slower noticing monsters.
============
*/
bool FindTarget(edict_t *self)
{
    edict_t     *client;
    bool        heardit;
    int         r;

    if (self->monsterinfo.aiflags & AI_GOOD_GUY) {
        if (self->goalentity && self->goalentity->inuse && self->goalentity->classname)
            if (strcmp(self->goalentity->classname, "target_actor") == 0)
                return false;

        //FIXME look for monsters?
        return false;
    }

    // if we're going to a combat point, just proceed
    if (self->monsterinfo.aiflags & AI_COMBAT_POINT)
        return false;

// if the first spawnflag bit is set, the monster will only wake up on
// really seeing the player, not another monster getting angry or hearing
// something

// revised behavior so they will wake up if they "see" a player make a noise
// but not weapon impact/explosion noises

    heardit = false;
    if ((level.sight_entity_framenum >= (level.framenum - 1)) && !(self->spawnflags & 1)) {
        client = level.sight_entity;
        if (client->enemy == self->enemy)
            return false;
    } else if (level.sound_entity_framenum >= (level.framenum - 1)) {
        client = level.sound_entity;
        heardit = true;
    } else if (!(self->enemy) && (level.sound2_entity_framenum >= (level.framenum - 1)) && !(self->spawnflags & 1)) {
        client = level.sound2_entity;
        heardit = true;
    } else {
        client = level.sight_client;
        if (!client)
            return false;   // no clients to get mad at
    }

    // if the entity went away, forget it
    if (!client->inuse)
        return false;

    /* Q2PRO-X 1.5: a Snake Combat Proxy is never a stock sight/sound/client
     * candidate.  Only the central combat module may point a monster at one, and
     * only after saving that monster's exact pre-combat target state. */
    if (Q2PX_SnakeCombat_RejectStockTarget(client))
        return false;

    if (client == self->enemy)
        return true;    // JDC false;

    if (client->client) {
        if (client->flags & FL_NOTARGET)
            return false;
    } else if (client->svflags & SVF_MONSTER) {
        if (!client->enemy)
            return false;
        if (client->enemy->flags & FL_NOTARGET)
            return false;
    } else if (heardit) {
        if (client->owner->flags & FL_NOTARGET)
            return false;
    } else
        return false;

    if (!heardit) {
        r = range(self, client);

        if (r == RANGE_FAR)
            return false;

// this is where we would check invisibility

        // is client in an spot too dark to be seen?
        if (client->light_level <= 5)
            return false;

        if (!visible(self, client))
            return false;

        if (r == RANGE_NEAR) {
            if (client->show_hostile < level.framenum && !infront(self, client))
                return false;
        } else if (r == RANGE_MID) {
            if (!infront(self, client))
                return false;
        }

        self->enemy = client;

        if (strcmp(self->enemy->classname, "player_noise") != 0) {
            self->monsterinfo.aiflags &= ~AI_SOUND_TARGET;

            if (!self->enemy->client) {
                /* Second unguarded site: a player_noise whose own enemy is
                 * gone leaves this NULL and the next test dereferences it. */
                self->enemy = self->enemy->enemy;
                if (!self->enemy) {
                    q2px_ai_null_enemy_hits++;
                    q2px_ai_null_enemy_sites |= Q2PX_AI_SITE_RUN_NOISE;
                    return false;
                }
                if (!self->enemy->client) {
                    self->enemy = NULL;
                    return false;
                }
            }
        }
    } else { // heardit
        vec3_t  temp;

        if (self->spawnflags & 1) {
            if (!visible(self, client))
                return false;
        } else {
            if (!gi.inPHS(self->s.origin, client->s.origin))
                return false;
        }

        VectorSubtract(client->s.origin, self->s.origin, temp);

        if (VectorLength(temp) > 1000)  // too far to hear
            return false;

        // check area portals - if they are different and not connected then we can't hear it
        if (client->areanum != self->areanum)
            if (!gi.AreasConnected(self->areanum, client->areanum))
                return false;

        self->ideal_yaw = vectoyaw(temp);
        M_ChangeYaw(self);

        // hunt the sound for a bit; hopefully find the real player
        self->monsterinfo.aiflags |= AI_SOUND_TARGET;
        self->enemy = client;
    }

//
// got one
//
    FoundTarget(self);

    if (!(self->monsterinfo.aiflags & AI_SOUND_TARGET) && (self->monsterinfo.sight))
        self->monsterinfo.sight(self, self->enemy);

    return true;
}

//=============================================================================

/*
============
FacingIdeal

============
*/
bool FacingIdeal(edict_t *self)
{
    float   delta;

    delta = anglemod(self->s.angles[YAW] - self->ideal_yaw);
    if (delta > 45 && delta < 315)
        return false;
    return true;
}

//=============================================================================

/* every accepted attack decision (melee or missile) - objective tally */
unsigned q2px_ai_attack_accepts;

bool M_CheckAttack(edict_t *self)
{
    vec3_t  spot1, spot2;
    float   chance;
    trace_t tr;

    /* Third unguarded site.  Every monster's own checkattack calls into this
     * one, so a monster that lost its enemy between frames dies here. */
    if (!self->enemy) {
        q2px_ai_null_enemy_hits++;
        q2px_ai_null_enemy_sites |= Q2PX_AI_SITE_CHECKATTACK;
        return false;
    }

    if (self->enemy->health > 0) {
        // see if any entities are in the way of the shot
        VectorCopy(self->s.origin, spot1);
        spot1[2] += self->viewheight;
        VectorCopy(self->enemy->s.origin, spot2);
        spot2[2] += self->enemy->viewheight;

        tr = gi.trace(spot1, NULL, NULL, spot2, self, CONTENTS_SOLID | CONTENTS_MONSTER | CONTENTS_SLIME | CONTENTS_LAVA | CONTENTS_WINDOW);

        // do we have a clear shot?
        if (tr.ent != self->enemy)
            return false;
    }

    // melee attack
    if (enemy_range == RANGE_MELEE) {
        // don't always melee in easy mode
        if (skill->value == 0 && (Q_rand() & 3))
            return false;
        if (self->monsterinfo.melee)
            self->monsterinfo.attack_state = AS_MELEE;
        else
            self->monsterinfo.attack_state = AS_MISSILE;
        q2px_ai_attack_accepts++;
        return true;
    }

// missile attack
    if (!self->monsterinfo.attack)
        return false;

    if (level.framenum < self->monsterinfo.attack_finished)
        return false;

    if (enemy_range == RANGE_FAR)
        return false;

    if (self->monsterinfo.aiflags & AI_STAND_GROUND)
        chance = 0.4f;
    else if (enemy_range == RANGE_MELEE)
        chance = 0.2f;
    else if (enemy_range == RANGE_NEAR)
        chance = 0.1f;
    else if (enemy_range == RANGE_MID)
        chance = 0.02f;
    else
        return false;

    if (skill->value == 0)
        chance *= 0.5f;
    else if (skill->value >= 2)
        chance *= 2;

    if (random() < chance) {
        self->monsterinfo.attack_state = AS_MISSILE;
        self->monsterinfo.attack_finished = level.framenum + 2 * random() * BASE_FRAMERATE;
        q2px_ai_attack_accepts++;
        return true;
    }

    if (self->flags & FL_FLY) {
        if (random() < 0.3f)
            self->monsterinfo.attack_state = AS_SLIDING;
        else
            self->monsterinfo.attack_state = AS_STRAIGHT;
    }

    return false;
}

/*
=============
ai_run_melee

Turn and close until within an angle to launch a melee attack
=============
*/
static void ai_run_melee(edict_t *self)
{
    self->ideal_yaw = enemy_yaw;
    M_ChangeYaw(self);

    if (FacingIdeal(self)) {
        self->monsterinfo.melee(self);
        self->monsterinfo.attack_state = AS_STRAIGHT;
    }
}

/*
=============
ai_run_missile

Turn in place until within an angle to launch a missile attack
=============
*/
static void ai_run_missile(edict_t *self)
{
    self->ideal_yaw = enemy_yaw;
    M_ChangeYaw(self);

    if (FacingIdeal(self)) {
        self->monsterinfo.attack(self);
        self->monsterinfo.attack_state = AS_STRAIGHT;
    }
}

/*
=============
ai_run_slide

Strafe sideways, but stay at approximately the same range
=============
*/
static void ai_run_slide(edict_t *self, float distance)
{
    float   ofs;

    self->ideal_yaw = enemy_yaw;
    M_ChangeYaw(self);

    if (self->monsterinfo.lefty)
        ofs = 90;
    else
        ofs = -90;

    if (M_walkmove(self, self->ideal_yaw + ofs, distance))
        return;

    self->monsterinfo.lefty = 1 - self->monsterinfo.lefty;
    M_walkmove(self, self->ideal_yaw - ofs, distance);
}

/*
=============
ai_checkattack

Decides if we're going to attack or do something else
used by ai_run and ai_stand
=============
*/
static bool ai_checkattack(edict_t *self, float dist)
{
    vec3_t      temp;
    bool        hesDeadJim;

// this causes monsters to run blindly to the combat point w/o firing
    if (self->goalentity) {
        if (self->monsterinfo.aiflags & AI_COMBAT_POINT)
            return false;

        if ((self->monsterinfo.aiflags & AI_SOUND_TARGET) && self->enemy) {
            if ((level.framenum - self->enemy->last_sound_framenum) > 5.0f * BASE_FRAMERATE) {
                if (self->goalentity == self->enemy) {
                    if (self->movetarget)
                        self->goalentity = self->movetarget;
                    else
                        self->goalentity = NULL;
                }
                self->monsterinfo.aiflags &= ~AI_SOUND_TARGET;
                if (self->monsterinfo.aiflags & AI_TEMP_STAND_GROUND)
                    self->monsterinfo.aiflags &= ~(AI_STAND_GROUND | AI_TEMP_STAND_GROUND);
            } else {
                self->show_hostile = level.framenum + 1 * BASE_FRAMERATE;
                return false;
            }
        }
    }

    enemy_vis = false;

// see if the enemy is dead
    hesDeadJim = false;
    if ((!self->enemy) || (!self->enemy->inuse)) {
        hesDeadJim = true;
    } else if (self->monsterinfo.aiflags & AI_MEDIC) {
        if (self->enemy->health > 0) {
            hesDeadJim = true;
            self->monsterinfo.aiflags &= ~AI_MEDIC;
        }
    } else {
        if (self->monsterinfo.aiflags & AI_BRUTAL) {
            if (self->enemy->health <= -80)
                hesDeadJim = true;
        } else {
            if (self->enemy->health <= 0)
                hesDeadJim = true;
        }
    }

    if (hesDeadJim) {
        self->enemy = NULL;
        // FIXME: look all around for other targets
        if (self->oldenemy && self->oldenemy->health > 0) {
            self->enemy = self->oldenemy;
            self->oldenemy = NULL;
            HuntTarget(self);
        } else {
            if (self->movetarget) {
                self->goalentity = self->movetarget;
                self->monsterinfo.walk(self);
            } else {
                // we need the pausetime otherwise the stand code
                // will just revert to walking with no target and
                // the monsters will wonder around aimlessly trying
                // to hunt the world entity
                self->monsterinfo.pause_framenum = INT_MAX;
                self->monsterinfo.stand(self);
            }
            return true;
        }
    }

    self->show_hostile = level.framenum + 1 * BASE_FRAMERATE;   // wake up other monsters

// check knowledge of enemy
    enemy_vis = visible(self, self->enemy);
    if (enemy_vis) {
        self->monsterinfo.search_framenum = level.framenum + 5 * BASE_FRAMERATE;
        VectorCopy(self->enemy->s.origin, self->monsterinfo.last_sighting);
    }

// look for other coop players here
//  if (coop && self->monsterinfo.search_framenum < level.framenum)
//  {
//      if (FindTarget (self))
//          return true;
//  }

    enemy_range = range(self, self->enemy);
    VectorSubtract(self->enemy->s.origin, self->s.origin, temp);
    enemy_yaw = vectoyaw(temp);

    // JDC self->ideal_yaw = enemy_yaw;

    if (self->monsterinfo.attack_state == AS_MISSILE) {
        ai_run_missile(self);
        return true;
    }
    if (self->monsterinfo.attack_state == AS_MELEE) {
        ai_run_melee(self);
        return true;
    }

    // if enemy is not currently visible, we will never attack
    if (!enemy_vis)
        return false;

    return self->monsterinfo.checkattack(self);
}

/*
=============
ai_run

The monster has an enemy it is trying to kill
=============
*/
void ai_run(edict_t *self, float dist)
{
    vec3_t      v;
    edict_t     *tempgoal;
    edict_t     *save;
    bool        new;
    edict_t     *marker;
    float       d1, d2;
    trace_t     tr;
    vec3_t      v_forward, v_right;
    float       left, center, right;
    vec3_t      left_target, right_target;

    // if we're going to a combat point, just proceed
    if (self->monsterinfo.aiflags & AI_COMBAT_POINT) {
        M_MoveToGoal(self, dist);
        return;
    }

    if (self->monsterinfo.aiflags & AI_SOUND_TARGET) {
        VectorSubtract(self->s.origin, self->enemy->s.origin, v);
        if (VectorLength(v) < 64) {
            self->monsterinfo.aiflags |= (AI_STAND_GROUND | AI_TEMP_STAND_GROUND);
            self->monsterinfo.stand(self);
            return;
        }

        M_MoveToGoal(self, dist);

        if (!FindTarget(self))
            return;
    }

    if (ai_checkattack(self, dist))
        return;

    if (self->monsterinfo.attack_state == AS_SLIDING) {
        ai_run_slide(self, dist);
        return;
    }

    if (enemy_vis) {
        M_MoveToGoal(self, dist);
        self->monsterinfo.aiflags &= ~AI_LOST_SIGHT;
        VectorCopy(self->enemy->s.origin, self->monsterinfo.last_sighting);
        self->monsterinfo.trail_framenum = level.framenum;
        return;
    }

    // coop will change to another enemy if visible
    if (coop->value) {
        // FIXME: insane guys get mad with this, which causes crashes!
        if (FindTarget(self))
            return;
    }

    if ((self->monsterinfo.search_framenum) && (level.framenum > (self->monsterinfo.search_framenum + 20 * BASE_FRAMERATE))) {
        M_MoveToGoal(self, dist);
        self->monsterinfo.search_framenum = 0;
        return;
    }

    save = self->goalentity;
    tempgoal = G_Spawn();
    self->goalentity = tempgoal;

    new = false;

    if (!(self->monsterinfo.aiflags & AI_LOST_SIGHT)) {
        // just lost sight of the player, decide where to go first
        self->monsterinfo.aiflags |= (AI_LOST_SIGHT | AI_PURSUIT_LAST_SEEN);
        self->monsterinfo.aiflags &= ~(AI_PURSUE_NEXT | AI_PURSUE_TEMP);
        new = true;
    }

    if (self->monsterinfo.aiflags & AI_PURSUE_NEXT) {
        self->monsterinfo.aiflags &= ~AI_PURSUE_NEXT;

        // give ourself more time since we got this far
        self->monsterinfo.search_framenum = level.framenum + 5 * BASE_FRAMERATE;

        if (self->monsterinfo.aiflags & AI_PURSUE_TEMP) {
            self->monsterinfo.aiflags &= ~AI_PURSUE_TEMP;
            marker = NULL;
            VectorCopy(self->monsterinfo.saved_goal, self->monsterinfo.last_sighting);
            new = true;
        } else if (self->monsterinfo.aiflags & AI_PURSUIT_LAST_SEEN) {
            self->monsterinfo.aiflags &= ~AI_PURSUIT_LAST_SEEN;
            marker = PlayerTrail_PickFirst(self);
        } else {
            marker = PlayerTrail_PickNext(self);
        }

        if (marker) {
            VectorCopy(marker->s.origin, self->monsterinfo.last_sighting);
            self->monsterinfo.trail_framenum = marker->timestamp;
            self->s.angles[YAW] = self->ideal_yaw = marker->s.angles[YAW];
            new = true;
        }
    }

    VectorSubtract(self->s.origin, self->monsterinfo.last_sighting, v);
    d1 = VectorLength(v);
    if (d1 <= dist) {
        self->monsterinfo.aiflags |= AI_PURSUE_NEXT;
        dist = d1;
    }

    VectorCopy(self->monsterinfo.last_sighting, self->goalentity->s.origin);

    if (new) {
        tr = gi.trace(self->s.origin, self->mins, self->maxs, self->monsterinfo.last_sighting, self, MASK_PLAYERSOLID);
        if (tr.fraction < 1) {
            VectorSubtract(self->goalentity->s.origin, self->s.origin, v);
            d1 = VectorLength(v);
            center = tr.fraction;
            d2 = d1 * ((center + 1) / 2);
            self->s.angles[YAW] = self->ideal_yaw = vectoyaw(v);
            AngleVectors(self->s.angles, v_forward, v_right, NULL);

            VectorSet(v, d2, -16, 0);
            G_ProjectSource(self->s.origin, v, v_forward, v_right, left_target);
            tr = gi.trace(self->s.origin, self->mins, self->maxs, left_target, self, MASK_PLAYERSOLID);
            left = tr.fraction;

            VectorSet(v, d2, 16, 0);
            G_ProjectSource(self->s.origin, v, v_forward, v_right, right_target);
            tr = gi.trace(self->s.origin, self->mins, self->maxs, right_target, self, MASK_PLAYERSOLID);
            right = tr.fraction;

            center = (d1 * center) / d2;
            if (left >= center && left > right) {
                if (left < 1) {
                    VectorSet(v, d2 * left * 0.5f, -16, 0);
                    G_ProjectSource(self->s.origin, v, v_forward, v_right, left_target);
                }
                VectorCopy(self->monsterinfo.last_sighting, self->monsterinfo.saved_goal);
                self->monsterinfo.aiflags |= AI_PURSUE_TEMP;
                VectorCopy(left_target, self->goalentity->s.origin);
                VectorCopy(left_target, self->monsterinfo.last_sighting);
                VectorSubtract(self->goalentity->s.origin, self->s.origin, v);
                self->s.angles[YAW] = self->ideal_yaw = vectoyaw(v);
            } else if (right >= center && right > left) {
                if (right < 1) {
                    VectorSet(v, d2 * right * 0.5f, 16, 0);
                    G_ProjectSource(self->s.origin, v, v_forward, v_right, right_target);
                }
                VectorCopy(self->monsterinfo.last_sighting, self->monsterinfo.saved_goal);
                self->monsterinfo.aiflags |= AI_PURSUE_TEMP;
                VectorCopy(right_target, self->goalentity->s.origin);
                VectorCopy(right_target, self->monsterinfo.last_sighting);
                VectorSubtract(self->goalentity->s.origin, self->s.origin, v);
                self->s.angles[YAW] = self->ideal_yaw = vectoyaw(v);
            }
        }
    }

    M_MoveToGoal(self, dist);

    G_FreeEdict(tempgoal);

    if (self->inuse)
        self->goalentity = save;
}
