/* Client-local hit feedback for both classic and extended servers.
 *
 * Classic blood/armor events have no attacker or damage count. Correlate
 * received contacts with received weapon fire, after the complete outer
 * message supplies its muzzle flashes and snapshot. Prediction never emits
 * audio. Visual visibility, AVFX and Ghost suppression do not gate this path.
 * An explicit damage report takes precedence over the classic fallback.
 */
#include "client.h"
#include "ghost.h"
#include <float.h>

#define HIT_CONTACTS 64
#define HIT_SHOTS 128
#define HIT_MUZZLES 32
#define HIT_RAILS 8
#define HIT_EXPLOSIONS 16
#define HIT_VOICES 16

typedef struct {
    int entity;
    weapon_sound_group_t weapon;
    vec3_t start, forward;
    unsigned time;
    unsigned serial;
    bool active;
} hit_shot_t;

static struct {
    bool open, in_message;
    int damage;
    int contacts, muzzles, rails, explosions, voices, next_shot;
    unsigned next_serial;
    struct { vec3_t pos; } contact[HIT_CONTACTS];
    struct { int entity, weapon; } muzzle[HIT_MUZZLES];
    struct { vec3_t start, end; } rail[HIT_RAILS];
    struct { vec3_t pos; } explosion[HIT_EXPLOSIONS];
    struct { int entity; bool positioned; vec3_t pos; } voice[HIT_VOICES];
    hit_shot_t shot[HIT_SHOTS];
    struct { unsigned time, serial; int frame, source; } feedback[MAX_EDICTS];
} hit;

static cvar_t *s_hitsound, *s_hitsound_style;
static qhandle_t hit_single, hit_tones[4];

static cvar_t *scr_fight_accuracy, *scr_fight_time;

// One server muzzle event = one discharge. A burst/pellet spread can
// contribute at most one hit, even across adjacent messages.
static struct {
    unsigned when, serial;
    weapon_sound_group_t weapon;
    int player, gun, shots, hits;
    bool scored;
} fight;

static const char *fight_weapon(weapon_sound_group_t weapon)
{
    switch (weapon) {
    case WSG_MACHINEGUN: return "MG";
    case WSG_CHAINGUN: return "CG";
    case WSG_RAILGUN: return "RG";
    case WSG_SHOTGUN: return "SG";
    case WSG_SUPERSHOTGUN: return "SSG";
    default: return NULL;
    }
}

bool CL_FightEnabled(void)
{
    return scr_fight_accuracy && scr_fight_accuracy->integer;
}

static void fight_changed(cvar_t *self)
{
    memset(&fight, 0, sizeof(fight));
}

static bool fight_playing(void)
{
    if (!CL_FightEnabled() || cls.demo.playback ||
        (sv_running && sv_running->integer == ss_broadcast) ||
        cls.state != ca_active || !cl.frame.valid || cl.frame.ps.pmove.pm_type != PM_NORMAL ||
        cl.frame.ps.stats[STAT_HEALTH] <= 0 || cl.frame.ps.stats[STAT_SPECTATOR] ||
        cl.frame.ps.stats[STAT_CHASE]) {
        fight.shots = 0;
        return false;
    }
    if (fight.player != cl.frame.clientNum || fight.gun != cl.frame.ps.gunindex ||
        cls.realtime - fight.when > Q_clipf(scr_fight_time->value,1,10)*1000)
        fight.shots = 0;
    return true;
}

static void fight_shot(const hit_shot_t *shot)
{
    if (!fight_playing() || !fight_weapon(shot->weapon)) {
        fight.shots = 0;
        return;
    }
    if (!fight.shots || fight.weapon != shot->weapon) {
        memset(&fight,0,sizeof(fight));
        fight.player = cl.frame.clientNum;
        fight.gun = cl.frame.ps.gunindex;
        fight.weapon = shot->weapon;
    }
    fight.shots++;
    fight.scored = false;
    fight.when = shot->time;
    fight.serial = shot->serial;
}

static void fight_hit(unsigned serial, bool confirmed)
{
    if (!fight.shots || fight.scored || cls.realtime - fight.when > 150) return;
    if (serial != fight.serial && !confirmed) return;
    fight.scored = true;
    fight.hits++;
}

bool CL_FightResult(char *out, size_t size)
{
    if (!fight_playing() || !fight.shots) return false;
    Q_snprintf(out,size,"%s  %d/%d  ~%.0f%%",fight_weapon(fight.weapon),
               fight.hits,fight.shots,100.0*fight.hits/fight.shots);
    return true;
}

void CL_HitSound_Init(void)
{
    scr_fight_accuracy = Cvar_Get("scr_fight_accuracy", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    scr_fight_accuracy->changed = fight_changed;
    scr_fight_time = Cvar_Get("scr_fight_time", "3", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_hitsound = Cvar_Get("s_hitsound", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_hitsound_style = Cvar_Get("s_hitsound_style", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}

void CL_HitSound_RegisterSounds(void)
{
    hit_single = S_RegisterSound("weapons/marker.wav");
    hit_tones[0] = S_RegisterSound("q2pro-x/hitsounds/hit-1.wav");
    hit_tones[1] = S_RegisterSound("q2pro-x/hitsounds/hit-2.wav");
    hit_tones[2] = S_RegisterSound("q2pro-x/hitsounds/hit-3.wav");
    hit_tones[3] = S_RegisterSound("q2pro-x/hitsounds/hit-4.wav");
}

void CL_HitSound_Reset(void)
{
    memset(&hit, 0, sizeof(hit));
    memset(&fight, 0, sizeof(fight));
}

bool CL_HitSound_BeginServerMessage(void)
{
    /* Demos use their own read buffer. A transaction flag identifies the
     * outer parser invocation for live packets AND demos, without a nested
     * compressed message discarding or flushing its parent's contacts. */
    if (hit.in_message)
        return false;
    hit.in_message = true;
    hit.open = s_hitsound && !cls.demo.seeking && (s_hitsound->integer || fight_playing());
    hit.damage = hit.contacts = hit.muzzles = hit.rails = hit.explosions = hit.voices = 0;
    return true;
}

void CL_HitSound_MuzzleFlash(int entity, int weapon)
{
    if (!hit.open || hit.muzzles == HIT_MUZZLES)
        return;
    hit.muzzle[hit.muzzles].entity = entity;
    hit.muzzle[hit.muzzles++].weapon = weapon;
}

void CL_HitSound_ServerSound(const char *name, int entity, int channel, const vec3_t pos)
{
    static const char *const player_voices[] = {
        "pain25_1.wav", "pain25_2.wav", "pain50_1.wav", "pain50_2.wav",
        "pain75_1.wav", "pain75_2.wav", "pain100_1.wav", "pain100_2.wav",
        "death1.wav", "death2.wav", "death3.wav", "death4.wav"
    };
    if (!hit.open || !name || channel != CHAN_VOICE || entity <= 0
        || entity >= MAX_EDICTS || entity == cl.frame.clientNum + 1 || hit.voices == HIT_VOICES)
        return;
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (*base == '*')
        base++;
    bool recognized = false;
    if (entity <= cl.maxclients) {
        for (int i = 0; i < q_countof(player_voices); i++)
            recognized |= !Q_strcasecmp(base, player_voices[i]);
    } else {
        const centity_state_t *st = &cl_entities[entity].current;
        const char *model = cl.configstrings[cl.csr.models + st->modelindex];
        recognized = st->modelindex && model && !strncmp(model, "models/monsters/", 16)
                     && Q_strcasestr(base, "pain") != NULL;
    }
    if (!recognized)
        return;
    hit.voice[hit.voices].entity = entity;
    hit.voice[hit.voices].positioned = pos != NULL;
    if (pos)
        VectorCopy(pos, hit.voice[hit.voices].pos);
    hit.voices++;
    RocketDiag_Log("HIT_VOICE", "entity=%d positioned=%d sound=%s", entity, pos != NULL, name);
}

void CL_HitSound_TempEntity(int type, const vec3_t pos, const vec3_t end, int count)
{
    if (type == TE_BLOOD || type == TE_DAMAGE_DEALT)
        RocketDiag_Log("HIT_CUE", "type=%d enabled=%d open=%d transaction=%d",
                       type, s_hitsound ? s_hitsound->integer : -1, hit.open, hit.in_message);
    if (!hit.open)
        return;
    switch (type) {
    case TE_DAMAGE_DEALT:
        if (count > 0)
            hit.damage = min(hit.damage + count, 32767);
        break;
    case TE_BLOOD:
    case TE_SPARKS:
    case TE_BULLET_SPARKS:
    case TE_SCREEN_SPARKS:
    case TE_SHIELD_SPARKS:
        if (hit.contacts < HIT_CONTACTS) {
            VectorCopy(pos, hit.contact[hit.contacts].pos);
            hit.contacts++;
        }
        break;
    case TE_RAILTRAIL:
    case TE_RAILTRAIL2:
        if (hit.rails < HIT_RAILS) {
            VectorCopy(pos, hit.rail[hit.rails].start);
            VectorCopy(end, hit.rail[hit.rails].end);
            hit.rails++;
        }
        break;
    case TE_ROCKET_EXPLOSION:
    case TE_ROCKET_EXPLOSION_WATER:
    case TE_GRENADE_EXPLOSION:
    case TE_GRENADE_EXPLOSION_WATER:
    case TE_BFG_BIGEXPLOSION:
        if (hit.explosions < HIT_EXPLOSIONS) {
            VectorCopy(pos, hit.explosion[hit.explosions].pos);
            hit.explosions++;
        }
        break;
    default:
        break; /* World impacts, prediction and gib bursts are not hits. */
    }
}

static weapon_sound_group_t hit_weapon(int muzzle)
{
    switch (muzzle) {
    case MZ_MACHINEGUN: return WSG_MACHINEGUN;
    case MZ_CHAINGUN1: case MZ_CHAINGUN2: case MZ_CHAINGUN3: return WSG_CHAINGUN;
    case MZ_SHOTGUN: return WSG_SHOTGUN;
    case MZ_SSHOTGUN: return WSG_SUPERSHOTGUN;
    case MZ_RAILGUN: return WSG_RAILGUN;
    case MZ_BLASTER: case MZ_BLASTER2: return WSG_BLASTER;
    case MZ_HYPERBLASTER: case MZ_BLUEHYPERBLASTER: return WSG_HYPERBLASTER;
    case MZ_ROCKET: return WSG_ROCKETLAUNCHER;
    case MZ_GRENADE: return WSG_GRENADELAUNCHER;
    case MZ_BFG: case MZ_BFG2: return WSG_BFG;
    default: return WSG_NONE;
    }
}

static void hit_store_muzzles(void)
{
    for (int i = 0; i < hit.muzzles; i++) {
        int ent = hit.muzzle[i].entity;
        weapon_sound_group_t weapon = hit_weapon(hit.muzzle[i].weapon);
        vec3_t angles;
        hit_shot_t *shot;
        if (ent <= 0 || ent >= MAX_EDICTS || weapon == WSG_NONE)
            continue;
        shot = &hit.shot[hit.next_shot];
        hit.next_shot = (hit.next_shot + 1) % HIT_SHOTS;
        shot->active = true;
        shot->entity = ent;
        shot->weapon = weapon;
        shot->time = cls.realtime;
        shot->serial = ++hit.next_serial;
        if (!shot->serial)
            shot->serial = ++hit.next_serial;
        if (ent == cl.frame.clientNum + 1) {
            if (scr_fight_accuracy->integer) fight_shot(shot);
            /* Received pose, not the newer predicted aim. A late confirmation
             * must remain tied to the shot the server actually processed. */
            for (int a = 0; a < 3; a++) {
                shot->start[a] = cl.frame.ps.pmove.origin[a] * 0.125f
                                 + cl.frame.ps.viewoffset[a];
                angles[a] = cl.frame.ps.viewangles[a];
            }
        } else {
            VectorCopy(cl_entities[ent].current.origin, shot->start);
            shot->start[2] += 22;
            VectorCopy(cl_entities[ent].current.angles, angles);
            angles[0] *= 3; /* stock player entity pitch is divided by three */
        }
        AngleVectors(angles, shot->forward, NULL, NULL);
    }
}

static float hit_body_distance(const vec3_t pos, const vec3_t origin,
                                const vec3_t mins, const vec3_t maxs)
{
    float distance = 0;
    for (int a = 0; a < 3; a++) {
        float delta = pos[a] - Q_clipf(pos[a], origin[a] + mins[a], origin[a] + maxs[a]);
        distance += delta * delta;
    }
    return distance;
}

/* Pick a received living body, including the final hit that starts its death
 * animation. An already-dead body or nearby door spark is never a target. */
static int hit_target(const vec3_t pos)
{
    int best = 0;
    float best_distance = 24 * 24;
    vec3_t own_origin, own_mins = {-16, -16, -24}, own_maxs = {16, 16, 32};
    /* A server can omit our entity from the visible-entity list. Still compare
     * its received hull, so self damage cannot be assigned to a nearby enemy. */
    for (int a = 0; a < 3; a++)
        own_origin[a] = cl.frame.ps.pmove.origin[a] * 0.125f;
    float own_distance = hit_body_distance(pos, own_origin, own_mins, own_maxs);
    if (own_distance < best_distance) {
        best = cl.frame.clientNum + 1;
        best_distance = own_distance;
    }
    for (int i = 0; i < cl.frame.numEntities; i++) {
        const centity_state_t *st = &cl.entityStates[(cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK];
        int ent = st->number;
        const centity_t *cent;
        vec3_t mins, maxs;
        int death_first = 0, death_last = 0;
        if (ent <= 0 || ent >= MAX_EDICTS || !st->modelindex
            || (st->effects & EF_ROTATE) || (st->renderfx & RF_GLOW))
            continue;
        cent = &cl_entities[ent];
        if (ent <= cl.maxclients) {
            death_first = 178;
            death_last = 197;
        } else {
            const char *model = cl.configstrings[cl.csr.models + st->modelindex];
            if (strncmp(model, "models/monsters/", 16))
                continue;
            R_AvfxContact_MonsterDeathFrames(model, &death_first, &death_last);
        }
        if (death_first && st->frame >= death_first && st->frame <= death_last
            && cent->prev.frame >= death_first && cent->prev.frame <= death_last)
            continue;
        VectorCopy(cent->mins, mins);
        VectorCopy(cent->maxs, maxs);
        if (VectorCompare(mins, maxs)) {
            VectorSet(mins, -16, -16, -24);
            VectorSet(maxs, 16, 16, 32);
        }
        float distance = hit_body_distance(pos, st->origin, mins, maxs);
        if (Distance(st->origin, cent->prev.origin) < 128)
            distance = min(distance, hit_body_distance(pos, cent->prev.origin, mins, maxs));
        if (distance < best_distance) {
            best_distance = distance;
            best = ent;
        }
    }
    return best == cl.frame.clientNum + 1 ? 0 : best;
}

static float hit_path_score(const hit_shot_t *shot, const vec3_t pos, bool explosion)
{
    vec3_t delta;
    unsigned age = cls.realtime - shot->time;
    float spread = 0, speed = 0, width, along, off;
    if (!shot->active)
        return FLT_MAX;
    if (explosion && shot->weapon != WSG_ROCKETLAUNCHER
        && shot->weapon != WSG_GRENADELAUNCHER && shot->weapon != WSG_HANDGRENADE
        && shot->weapon != WSG_BFG)
        return FLT_MAX;
    switch (shot->weapon) {
    case WSG_MACHINEGUN: case WSG_CHAINGUN: spread = 500.0f / 8192; break;
    case WSG_SHOTGUN: spread = 500.0f / 8192; break;
    case WSG_SUPERSHOTGUN: spread = 1000.0f / 8192; break;
    case WSG_RAILGUN: break;
    case WSG_BLASTER: case WSG_HYPERBLASTER: speed = 1000; break;
    case WSG_ROCKETLAUNCHER: speed = 650; break;
    case WSG_BFG: speed = 400; break;
    case WSG_GRENADELAUNCHER: case WSG_HANDGRENADE:
        if (!explosion || age > 5000 || Distance(pos, shot->start) > 800 * age * 0.001f + 192)
            return FLT_MAX;
        return fabsf((float)age - 2500) / 2500;
    default: return FLT_MAX;
    }
    if ((!speed && age > 150) || (speed && age > 20000))
        return FLT_MAX;
    VectorSubtract(pos, shot->start, delta);
    along = DotProduct(delta, shot->forward);
    if (along < 0)
        return FLT_MAX;
    off = max(0.0f, DotProduct(delta, delta) - along * along);
    width = 40 + along * spread;
    if (off > width * width)
        return FLT_MAX;
    if (speed && fabsf(along - speed * age * 0.001f) > 192)
        return FLT_MAX;
    return off / (width * width) + (speed ? fabsf(along - speed * age * 0.001f) / 192 : age / 150.0f);
}

static bool hit_owned_path(const vec3_t pos, bool explosion, unsigned *serial, int voice_entity)
{
    float ours = FLT_MAX, other = FLT_MAX;
    *serial = 0;
    for (int i = 0; i < HIT_SHOTS; i++) {
        const hit_shot_t *shot = &hit.shot[i];
        if (voice_entity && shot->entity == voice_entity) {
            // The victim firing back is not a second attacker. A received
            // nearby blast attributable to that victim can be self damage.
            for (int e = 0; e < hit.explosions; e++) {
                const float *blast = hit.explosion[e].pos;
                if (Distance(pos, blast) <= 160 && hit_path_score(shot, blast, true) != FLT_MAX)
                    other = 0;
            }
            continue;
        }
        float score = hit_path_score(shot, pos, explosion);
        if (shot->entity == cl.frame.clientNum + 1) {
            if (score != FLT_MAX && score <= ours) {
                ours = score;
                *serial = shot->serial;
            }
        } else
            other = min(other, score);
    }
    /* Hand grenades have no muzzle flash. Reuse the existing non-consuming
     * local throw evidence; still require a received explosion at the body. */
    if (explosion && ours == FLT_MAX) {
        local_contact_source_t src;
        if (CL_ResolveLocalContactSource(pos, &src) && src.found
            && src.weapon == WSG_HANDGRENADE && src.age_ms <= 5000)
            ours = 0.5f;
    }
    // Voice identifies a victim, not an impact/attacker. Any plausible foreign
    // shot makes that evidence ambiguous, even if ours scores a little better.
    return ours != FLT_MAX && (other == FLT_MAX || (!voice_entity && ours + 0.15f < other));
}

static int hit_voice_target(unsigned *serial)
{
    for (int i = 0; i < hit.voices; i++) {
        int entity = hit.voice[i].entity;
        vec3_t pos;
        if (hit.voice[i].positioned) {
            // Server sound position remains available when the victim leaves PVS.
            VectorCopy(hit.voice[i].pos, pos);
        } else {
            bool present = false;
            for (int e = 0; e < cl.frame.numEntities; e++) {
                const centity_state_t *st = &cl.entityStates[(cl.frame.firstEntity + e) & PARSE_ENTITIES_MASK];
                if (st->number == entity) {
                    VectorCopy(st->origin, pos);
                    present = true;
                    break;
                }
            }
            if (!present)
                continue; // A stale invisible entity cannot locate the new pain.
        }
        if (hit_owned_path(pos, false, serial, entity))
            return entity;
        pos[2] += 22;
        if (hit_owned_path(pos, false, serial, entity))
            return entity;
    }
    return 0;
}

static bool hit_owned_rail(const vec3_t pos)
{
    vec3_t eye;
    for (int a = 0; a < 3; a++)
        eye[a] = cl.frame.ps.pmove.origin[a] * 0.125f + cl.frame.ps.viewoffset[a];
    for (int i = 0; i < hit.rails; i++) {
        vec3_t path, delta;
        float length, along, ours = Distance(eye, hit.rail[i].start);
        if (ours > 64)
            continue;
        bool foreign = false;
        for (int m = 0; m < hit.muzzles; m++) {
            int ent = hit.muzzle[m].entity;
            if (ent == cl.frame.clientNum + 1 || ent <= 0 || ent >= MAX_EDICTS
                || hit_weapon(hit.muzzle[m].weapon) != WSG_RAILGUN)
                continue;
            vec3_t remote;
            VectorCopy(cl_entities[ent].current.origin, remote);
            remote[2] += 22;
            if (Distance(remote, hit.rail[i].start) <= ours + 8)
                foreign = true;
        }
        if (foreign)
            continue;
        VectorSubtract(hit.rail[i].end, hit.rail[i].start, path);
        length = VectorNormalize(path);
        VectorSubtract(pos, hit.rail[i].start, delta);
        along = DotProduct(delta, path);
        if (along >= 0 && along <= length + 24
            && DotProduct(delta, delta) - along * along <= 24 * 24)
            return true;
    }
    return false;
}

void CL_HitSound_EndServerMessage(void)
{
    int target = 0;
    unsigned serial = 0;
    int source = 1; // contact; 2=received voice, 3=explicit damage
    hit.in_message = false;
    if (hit.contacts || hit.damage)
        RocketDiag_Log("HIT_STATE", "open=%d active=%d valid=%d pm=%d spec=%d chase=%d pov=%d clients=%d bodies=%d muzzles=%d contacts=%d",
                       hit.open, cls.state == ca_active, cl.frame.valid, cl.frame.ps.pmove.pm_type,
                       cl.frame.ps.stats[STAT_SPECTATOR], cl.frame.ps.stats[STAT_CHASE],
                       cl.frame.clientNum + 1, cl.maxclients, cl.frame.numEntities, hit.muzzles, hit.contacts);
    if (!hit.open)
        return;
    hit.open = false;
    if (cls.demo.seeking || cls.state != ca_active || !cl.frame.valid)
        return;
    hit_store_muzzles();
    if (!hit.damage) {
        if (cl.frame.ps.pmove.pm_type == PM_SPECTATOR || cl.frame.ps.stats[STAT_SPECTATOR]
            || cl.frame.ps.stats[STAT_CHASE])
            return;
        for (int c = 0; c < hit.contacts && !target; c++) {
            const float *pos = hit.contact[c].pos;
            int body = hit_target(pos);
            RocketDiag_Log("HIT_BODY", "body=%d pos=%.3f,%.3f,%.3f", body, pos[0], pos[1], pos[2]);
            if (!body)
                continue;
            bool path = hit_owned_path(pos, false, &serial, false);
            bool rail = !path && hit_owned_rail(pos);
            bool owned = path || rail;
            if (owned && scr_fight_accuracy->integer)
                fight_hit(path ? serial : 0,rail && fight.weapon == WSG_RAILGUN);
            RocketDiag_Log("HIT_PATH", "body=%d owned=%d", body, owned);
            for (int e = 0; e < hit.explosions && !owned; e++) {
                const float *blast = hit.explosion[e].pos;
                owned = Distance(pos, blast) <= 160 && hit_owned_path(blast, true, &serial, false);
            }
            if (owned)
                target = body;
        }
        if (!target) {
            target = hit_voice_target(&serial);
            source = 2;
        }
        if (!target)
            return;
        // Blood and voice can arrive in adjacent packets for the same shot.
        // Do not suppress a new shot or subsequent ordinary contact reports.
        if (hit.feedback[target].source && hit.feedback[target].source != source
            && ((serial && serial == hit.feedback[target].serial)
                || (!serial && hit.feedback[target].frame == cl.frame.number
                    && (unsigned)(cls.realtime - hit.feedback[target].time) <= 150))) {
            RocketDiag_Log("HIT_DEDUP", "entity=%d source=%d serial=%u", target, source, serial);
            return;
        }
    } else {
        source = 3;
        // A server damage total does not identify a delayed splash. Only
        // associate it with a single local hitscan event in this message.
        if (scr_fight_accuracy->integer && !hit.explosions && fight.when == cls.realtime) {
            int own=0;
            for (int i=0;i<hit.muzzles;i++)
                if (hit.muzzle[i].entity==cl.frame.clientNum+1) own++;
            if (own==1) fight_hit(0,true);
        }
    }
    if (!s_hitsound->integer) return;
    qhandle_t sound = hit_single;
    if (hit.damage && s_hitsound_style->integer == 1)
        sound = hit_tones[min((hit.damage - 1) / 25, 3)];
    /* One beep per received message: pellets, armor+blood, explicit damage
     * and a later Ghost visual reconciliation can never duplicate it. */
    RocketDiag_Log("HITSOUND", "source=%s damage=%d target=%d contacts=%d",
                   hit.damage ? "damage" : source == 2 ? "voice" : "classic", hit.damage, target, hit.contacts);
    if (target) {
        hit.feedback[target].time = cls.realtime;
        hit.feedback[target].serial = serial;
        hit.feedback[target].frame = cl.frame.number;
        hit.feedback[target].source = source;
    }
    S_StartTaggedSound(NULL, listener_entnum, 257, sound, 1, ATTN_NONE, 0, WSG_HITSOUND);
}
