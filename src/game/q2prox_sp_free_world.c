/* Free World: idle monsters walk instead of standing.  See the header. */
#include "g_local.h"
#include "q2prox_sp_free_world.h"

static cvar_t *cv_free_world;

/* Per-monster wander state.  A small table keyed by edict number, so no stock
 * field is repurposed and a save file carries nothing new: a reloaded monster
 * simply picks a fresh heading on its next think. */
typedef struct {
    float next_turn;        /* level.time at which the heading is re-rolled */
    float serial_time;      /* level.time the slot was claimed, for reuse */
    /* Looking towards a noise the player made behind it. */
    float look_until;
    float look_yaw;
    /* Deliberate obstacle avoidance: how many steps in a row were refused, and
     * how long the current way-around heading is committed for. */
    int   blocked_streak;
    float avoid_until;
    /* Pacing for the "a fight is happening near me" check. */
    float next_join_check;
} fw_state_t;

/* Why a monster is not wandering.  Ordered the way ShouldWander tests. */
typedef enum {
    FW_WHY_WANDERS = 0,
    FW_WHY_MASTER_OFF,
    FW_WHY_NOT_A_MONSTER,
    FW_WHY_DEAD,
    FW_WHY_HAS_ENEMY,
    FW_WHY_INVESTIGATING,   /* walking towards a noise it just heard */
    FW_WHY_NO_WALK,         /* no walk function or no current move */
    FW_WHY_FLIES_OR_SWIMS,
    FW_WHY_AIRBORNE,
    FW_WHY_NOT_A_STEPPER,
    FW_WHY_COUNT,
} fw_why_t;

static const char *const fw_why_name[FW_WHY_COUNT] = {
    "wandering", "master off", "not a monster", "dead", "has an enemy",
    "investigating a noise", "no walk animation", "flies or swims",
    "off the ground", "not a stepper (turret, or not spawned in yet)",
};

static fw_state_t fw_state[MAX_EDICTS];
static unsigned fw_stat_wander_ticks, fw_stat_turns, fw_stat_blocked;
static unsigned fw_stat_heard, fw_stat_looked, fw_stat_joined, fw_stat_avoided;
/* Turning towards a fight and actually ACQUIRING from it are different
 * outcomes: one number for both reads as 'the feature is dead' whenever
 * the monster turned but could not see him. */
static unsigned fw_stat_join_turns;
/* Ground covered by all wanderers, accumulated one step at a time.  Not a
 * distance FROM anywhere - there is no anchor and nothing to be far from. */
static double   fw_stat_walked_units;
static unsigned fw_stat_steps;

/* How long one heading is held, and how far a turn may swing.  A walk that
 * re-rolls every think reads as jitter; one that never re-rolls walks into a
 * wall and stays there. */
#define FW_TURN_MIN_SECONDS   2.0f
#define FW_TURN_MAX_SECONDS   5.0f
#define FW_TURN_SWING_DEGREES 110.0f

/* --- hearing -----------------------------------------------------------
 * "Монстры должны слышать шум сзади - то есть если игрок стрельнул или прыгнул
 * или открыл дверь то они должны поворачиваться и смотреть что вызвало шум
 * (если они стоят не глядя на место шума)" (PO, 2026-08-19).
 *
 * Stock already routes player noise into FindTarget, but only to decide whether
 * to ACQUIRE; a monster facing the other way simply never learns anything
 * happened.  This turns it to look, which is the part a player can see. */
#define FW_HEAR_RADIUS        1400.0f
#define FW_LOOK_SECONDS       2.2f
/* Already looking that way?  Then there is nothing to turn towards. */
#define FW_ALREADY_FACING_DEG 45.0f

/* --- joining a fight ---------------------------------------------------
 * "если он не далеко от игрока либо недалеко от играющих монстров, должен
 * повернуться в сторону игрока и заметить его". */
#define FW_JOIN_CHECK_SECONDS 0.6f
#define FW_JOIN_ALLY_RADIUS   1100.0f
#define FW_JOIN_PLAYER_RADIUS 1400.0f

/* --- not grinding into a wall ------------------------------------------
 * "Тыкнулись один раз - не получилось, развернулись и попытались обойти
 * препятствие, еще не получилось - развернулись и тд."  A random re-roll can
 * pick the same blocked direction again and again, so the way around is
 * DELIBERATE and it escalates: a small sidestep first, both sides, then a
 * bigger one, then straight back the way it came. */
static const float fw_avoid_offsets[] = {
    45.0f, -45.0f, 90.0f, -90.0f, 135.0f, -135.0f, 180.0f
};
/* How long a chosen way-around is committed for, so the monster actually walks
 * it instead of re-deciding on the next think. */
#define FW_AVOID_COMMIT_SECONDS 1.2f
/* How far ahead to look, as a multiple of this think's step.  Far enough to
 * turn before the bump, short enough that an ordinary corridor is not read as
 * a dead end. */
#define FW_LOOKAHEAD_STEPS 3.0f

/* A goal that has not been approached for this long is finished or
 * unreachable, and stops counting as scripted work. */
/* Choosing where to go next.  Candidates are traced from where the monster is
 * standing at that moment - there is no anchor, no radius and no memory of
 * where it started, so a monster that walks the length of the map is simply
 * somewhere else now and decides from there.
 *
 * A purely random swing was the old behaviour and it does not travel: it
 * bounces off the nearest wall and diffuses around one room.  Looking at what
 * is actually open from here and going that way follows the corridor and takes
 * the doorway. */
#define FW_HEADING_CANDIDATES 8
#define FW_HEADING_PROBE      640.0f
/* Keeping some momentum, so a monster does not turn back on itself every time
 * the timer expires and end up oscillating in place. */
#define FW_HEADING_FORWARD_BONUS 96.0f

void Q2PX_FreeWorld_Init(void)
{
    cv_free_world = gi.cvar("cl_sp_free_world", "0", 0);
    memset(fw_state, 0, sizeof(fw_state));
    fw_stat_wander_ticks = fw_stat_turns = fw_stat_blocked = 0;
    fw_stat_heard = fw_stat_looked = fw_stat_joined = fw_stat_avoided = 0;
    fw_stat_join_turns = 0;
    fw_stat_walked_units = 0.0;
    fw_stat_steps = 0;
}

static bool fw_enabled(void)
{
    /* Local single player only, exactly like the other SP experiments: never in
     * deathmatch or coop. */
    if (!cv_free_world || cv_free_world->value == 0)
        return false;
    if (deathmatch->value || coop->value)
        return false;
    return true;
}

static fw_why_t fw_why(edict_t *self)
{
    if (!fw_enabled())
        return FW_WHY_MASTER_OFF;
    if (!self || !self->inuse || !(self->svflags & SVF_MONSTER) || self->client)
        return FW_WHY_NOT_A_MONSTER;
    if (self->health <= 0 || self->deadflag != DEAD_NO)
        return FW_WHY_DEAD;
    if (self->enemy)
        return FW_WHY_HAS_ENEMY;
    if (self->monsterinfo.aiflags & AI_SOUND_TARGET)
        return FW_WHY_INVESTIGATING;
    if (!self->monsterinfo.walk || !self->monsterinfo.currentmove)
        return FW_WHY_NO_WALK;
    if (self->flags & (FL_FLY | FL_SWIM))
        return FW_WHY_FLIES_OR_SWIMS;
    if (!self->groundentity)
        return FW_WHY_AIRBORNE;
    if (self->movetype != MOVETYPE_STEP)
        return FW_WHY_NOT_A_STEPPER;
    return FW_WHY_WANDERS;
}

bool Q2PX_FreeWorld_ShouldWander(edict_t *self)
{
    if (!fw_enabled() || !self || !self->inuse)
        return false;
    if (self->health <= 0 || self->deadflag != DEAD_NO)
        return false;
    if (!(self->svflags & SVF_MONSTER) || self->client)
        return false;
    if (self->enemy)
        return false;                   /* it is already fighting something */
    /* Walking towards a noise it just heard is not scripting and finishes on
     * its own in a few seconds - let it arrive. */
    if (self->monsterinfo.aiflags & AI_SOUND_TARGET)
        return false;
    /* NOTHING else about the level's intentions holds it.
     *
     * An ambush monster standing in its corner, a path_corner patrol, a combat
     * point, a combattarget - those are exactly the thirty-year-old scripted
     * repetition Free World exists to get away from, and refusing them was my
     * own addition, never a requirement.  With the master on, a monster that
     * can walk, walks. */
    if (!self->monsterinfo.walk || !self->monsterinfo.currentmove)
        return false;
    /* Flyers and swimmers have their own idle motion; this is a floor walk. */
    if (self->flags & (FL_FLY | FL_SWIM))
        return false;
    if (!self->groundentity)
        return false;
    /* Only a real stepping walker.  SVF_MONSTER also rides on turret drivers and
     * a few props, and M_walkmove on something that is not MOVETYPE_STEP is not
     * a supported stock path. */
    if (self->movetype != MOVETYPE_STEP)
        return false;
    return true;
}

/* Does this monster have any business of its own?  Used by both the hearing
 * and the join-a-fight paths, which must never override scripted work or take a
 * monster away from a fight it is already in. */
static bool fw_idle_enough(const edict_t *e)
{
    if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
        return false;
    if (e->health <= 0 || e->deadflag != DEAD_NO)
        return false;
    if (e->enemy)
        return false;
    if (!e->monsterinfo.currentmove)
        return false;
    if (e->monsterinfo.aiflags & (AI_COMBAT_POINT | AI_GOOD_GUY))
        return false;
    if (e->combattarget)
        return false;
    return true;
}

void Q2PX_FreeWorld_NoteNoise(edict_t *who, const vec3_t where)
{
    if (!fw_enabled() || !who || !who->client)
        return;                     /* only what the PLAYER causes */
    fw_stat_heard++;

    for (int i = 1; i < globals.num_edicts; i++) {
        edict_t *e = &g_edicts[i];
        if (!fw_idle_enough(e))
            continue;
        vec3_t d;
        VectorSubtract(where, e->s.origin, d);
        float dist = VectorLength(d);
        if (dist > FW_HEAR_RADIUS)
            continue;
        /* Through a wall is fine - that is what hearing IS - but not through
         * half the map: the engine's own potentially-hearable set is the
         * cheapest honest answer, and it is what stock uses for noise too. */
        if (!gi.inPHS(e->s.origin, where))
            continue;
        float yaw = vectoyaw(d);
        float delta = anglemod(yaw - e->s.angles[YAW]);
        if (delta > 180.0f)
            delta -= 360.0f;
        if (fabsf(delta) <= FW_ALREADY_FACING_DEG)
            continue;               /* it is already looking that way */
        fw_state_t *st = &fw_state[i];
        st->look_yaw = yaw;
        st->look_until = level.time + FW_LOOK_SECONDS;
        fw_stat_looked++;
    }
}

/* Is a fight going on near this monster that it ought to notice?  Returns the
 * player when yes. */
static edict_t *fw_fight_nearby(const edict_t *self)
{
    edict_t *player = NULL;
    for (int i = 1; i <= (int)maxclients->value && i < globals.num_edicts; i++) {
        edict_t *c = &g_edicts[i];
        if (c->inuse && c->client && c->health > 0 && c->deadflag == DEAD_NO
            && !(c->flags & FL_NOTARGET)) {
            player = c;
            break;
        }
    }
    if (!player)
        return NULL;

    /* A FIGHT has to be happening.  Merely being near the player is not one:
     * that made every idle monster within the radius stand and stare at him
     * through a wall instead of walking, which is the opposite of the point.
     * "другой монстр (или монстры) атакуют игрока" - so somebody must actually
     * have him as its enemy. */
    vec3_t d;
    VectorSubtract(player->s.origin, self->s.origin, d);
    float to_player = VectorLength(d);

    for (int i = 1; i < globals.num_edicts; i++) {
        const edict_t *e = &g_edicts[i];
        if (e == self || !e->inuse || e->client || !(e->svflags & SVF_MONSTER))
            continue;
        if (e->health <= 0 || e->deadflag != DEAD_NO)
            continue;
        if (e->enemy != player)
            continue;
        /* Close to the fighter, or close to the player it is fighting - either
         * is near enough to notice that something is going on. */
        vec3_t ad;
        VectorSubtract(e->s.origin, self->s.origin, ad);
        if (VectorLength(ad) <= FW_JOIN_ALLY_RADIUS
            || to_player <= FW_JOIN_PLAYER_RADIUS)
            return player;
    }
    return NULL;
}

/* How far it could walk on this heading before something stops it.  Traced with
 * the monster's own hull from where it is standing now. */
static float fw_clear_distance(edict_t *self, float yaw)
{
    vec3_t fwd, end;
    vec3_t ang = { 0.0f, yaw, 0.0f };
    AngleVectors(ang, fwd, NULL, NULL);
    VectorMA(self->s.origin, FW_HEADING_PROBE, fwd, end);
    trace_t tr = gi.trace(self->s.origin, self->mins, self->maxs, end,
                          self, MASK_MONSTERSOLID);
    if (tr.startsolid)
        return 0.0f;
    /* An entity in the way is not a wall: a door opens when walked into, and
     * another monster steps aside.  Only world geometry shortens the answer. */
    if (tr.fraction < 1.0f && tr.ent != world)
        return FW_HEADING_PROBE;
    return FW_HEADING_PROBE * tr.fraction;
}

/* Where is there actually somewhere to go from HERE?  Everything is computed
 * from the current position; nothing older than this instant is consulted. */
static float fw_pick_open_heading(edict_t *self)
{
    float best_yaw = self->s.angles[YAW];
    float best_score = -1.0f;

    /* A random starting offset so a row of identical monsters in a corridor
     * does not pick the identical direction. */
    float base = random() * 360.0f;
    for (int i = 0; i < FW_HEADING_CANDIDATES; i++) {
        float yaw = anglemod(base + i * (360.0f / FW_HEADING_CANDIDATES));
        float score = fw_clear_distance(self, yaw);
        if (score <= 0.0f)
            continue;
        /* Prefer carrying on roughly forwards over doubling back. */
        float turn = anglemod(yaw - self->s.angles[YAW]);
        if (turn > 180.0f)
            turn -= 360.0f;
        if (fabsf(turn) < 60.0f)
            score += FW_HEADING_FORWARD_BONUS;
        /* A little noise so two equally open corridors are not always
         * resolved the same way. */
        score += random() * 64.0f;
        if (score > best_score) {
            best_score = score;
            best_yaw = yaw;
        }
    }
    return best_yaw;
}

/* Choose the next deliberate way around, escalating: a small sidestep, then
 * the other side, then a bigger one, and finally straight back the way it came.
 * Returns false when it is boxed in on every heading and should just wait.
 * Committed for long enough to actually be walked, so nothing is re-decided on
 * the next think. */
static bool fw_pick_way_around(edict_t *self, fw_state_t *st)
{
    if (st->avoid_until > level.time)
        return true;                /* already committed to one */

    float offset = fw_avoid_offsets[st->blocked_streak
                                    % (int)q_countof(fw_avoid_offsets)];
    st->blocked_streak++;
    if (st->blocked_streak >= (int)q_countof(fw_avoid_offsets) * 2) {
        /* Boxed in on every heading: wait instead of pinballing off the
         * corner for ever. */
        st->blocked_streak = 0;
        st->next_turn = level.time + FW_TURN_MAX_SECONDS;
        return false;
    }
    self->ideal_yaw = anglemod(self->s.angles[YAW] + offset);
    st->avoid_until = level.time + FW_AVOID_COMMIT_SECONDS;
    st->next_turn = st->avoid_until;
    fw_stat_avoided++;
    return true;
}

void Q2PX_FreeWorld_Wander(edict_t *self, float dist)
{
    int n = (int)(self - g_edicts);
    if (n <= 0 || n >= MAX_EDICTS)
        return;
    fw_state_t *st = &fw_state[n];

    /* 1 - a noise the player made behind it.  Turning to look comes before
     * everything else and stops the walk while it happens, because a monster
     * that keeps strolling away while its head snaps round reads as a glitch,
     * not as noticing something. */
    if (st->look_until > level.time) {
        self->ideal_yaw = st->look_yaw;
        M_ChangeYaw(self);
        fw_stat_wander_ticks++;
        /* Looking at the noise is also the moment it can SEE what made it. */
        FindTarget(self);
        return;
    }

    /* 2 - a fight is going on nearby.  Turn towards the player and let the
     * stock sight test do the acquiring, so nothing is noticed through a wall
     * that would not have been noticed anyway. */
    if (st->next_join_check <= level.time) {
        st->next_join_check = level.time + FW_JOIN_CHECK_SECONDS;
        edict_t *player = fw_fight_nearby(self);
        if (player) {
            vec3_t d;
            VectorSubtract(player->s.origin, self->s.origin, d);
            self->ideal_yaw = vectoyaw(d);
            M_ChangeYaw(self);
            fw_stat_wander_ticks++;
            fw_stat_join_turns++;
            if (FindTarget(self))
                fw_stat_joined++;
            return;
        }
    }

    if (st->next_turn <= 0.0f || level.time >= st->next_turn) {
        st->next_turn = level.time + FW_TURN_MIN_SECONDS
                      + random() * (FW_TURN_MAX_SECONDS - FW_TURN_MIN_SECONDS);
        self->ideal_yaw = fw_pick_open_heading(self);
        fw_stat_turns++;
    }
    M_ChangeYaw(self);
    fw_stat_wander_ticks++;
    if (dist <= 0.0f)
        return;
    /* Look ahead before stepping.  A refused step is information arriving one
     * think too late; the trace gives it now, so the detour starts before the
     * monster is already nose-first into the wall. */
    {
        vec3_t fwd, end;
        vec3_t ang = { 0.0f, self->s.angles[YAW], 0.0f };
        AngleVectors(ang, fwd, NULL, NULL);
        VectorMA(self->s.origin, dist * FW_LOOKAHEAD_STEPS, fwd, end);
        trace_t tr = gi.trace(self->s.origin, self->mins, self->maxs, end,
                              self, MASK_MONSTERSOLID);
        /* Entities are walked into deliberately: a closed door reads as solid,
         * and touching its trigger is exactly how a monster opens it. */
        if (tr.fraction < 1.0f && tr.ent == world && !tr.startsolid) {
            if (fw_pick_way_around(self, st))
                return;             /* turned; walk it next think */
        }
    }

    /* Walk where it is looking.  M_walkmove is the stock stepping helper: it
     * refuses a step into a wall or off a ledge, so this can neither clip
     * through geometry nor walk a monster off the map. */
    vec3_t before;
    VectorCopy(self->s.origin, before);
    bool moved = M_walkmove(self, self->s.angles[YAW], dist);
    /* A step runs the full stock move, which touches triggers: lava, a
     * trigger_hurt or a teleporter can kill or free the monster inside that
     * call.  Free World is the first thing that walks an idle monster into one,
     * so nothing may touch `self` afterwards without re-checking it. */
    if (!self->inuse || self->health <= 0 || self->deadflag != DEAD_NO)
        return;
    if (moved) {
        vec3_t step;
        VectorSubtract(self->s.origin, before, step);
        fw_stat_walked_units += VectorLength(step);
        fw_stat_steps++;
        st->blocked_streak = 0;
        return;
    }

    /* 4 - blocked.  "Тыкнулись один раз - не получилось, развернулись и
     * попытались обойти препятствие, еще не получилось - развернулись и тд."
     *
     * A random re-roll can pick the same blocked heading again, which is
     * exactly the grinding the PO objects to.  So the way around is chosen
     * deliberately and escalates - a small sidestep, the other side, a bigger
     * one, and finally straight back - and it is COMMITTED for long enough to
     * actually walk it before anything is re-decided. */
    fw_stat_blocked++;
    fw_pick_way_around(self, st);
}

void Q2PX_FreeWorld_Info(void)
{
    gi.cprintf(NULL, PRINT_HIGH,
               "Q2PRO-X Free World: %s (deathmatch/coop always off)\n",
               fw_enabled() ? "on" : "off");

    /* Which clause is holding each monster still.  "They are standing" and
     * "the wander refuses them for reason X" look identical from the floor. */
    {
        int tally[FW_WHY_COUNT] = { 0 };
        int total = 0;
        for (int i = 1; i < globals.num_edicts; i++) {
            edict_t *e = &g_edicts[i];
            if (!e->inuse || e->client || !(e->svflags & SVF_MONSTER))
                continue;
            if (e->classname && !strncmp(e->classname, "misc_", 5))
                continue;           /* scenery corpses carry the flag too */
            total++;
            tally[fw_why(e)]++;
        }
        gi.cprintf(NULL, PRINT_HIGH, "  monsters on the map: %d\n", total);
        for (int w = 0; w < FW_WHY_COUNT; w++) {
            if (!tally[w])
                continue;
            gi.cprintf(NULL, PRINT_HIGH, "    %-40s %d\n",
                       fw_why_name[w], tally[w]);
        }
    }
    gi.cprintf(NULL, PRINT_HIGH,
               "  wander ticks=%u turns=%u blocked=%u ways-around=%u\n",
               fw_stat_wander_ticks, fw_stat_turns, fw_stat_blocked,
               fw_stat_avoided);
    gi.cprintf(NULL, PRINT_HIGH,
               "  ground covered: %.0f units over %u steps\n",
               fw_stat_walked_units, fw_stat_steps);
    gi.cprintf(NULL, PRINT_HIGH,
               "  player noises=%u turned to look=%u | "
               "turned towards a fight=%u, of those acquired=%u\n",
               fw_stat_heard, fw_stat_looked,
               fw_stat_join_turns, fw_stat_joined);
}
