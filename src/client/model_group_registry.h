/* Pose registry for the gl_modulate_group_* model groups: which received frames
 * of which actor model are a dying/dead body.  Engine-free so the API test and
 * tools/check_model_group.py exercise this exact table.
 *
 * Every interval is one death move of src/game, copied from its mmove_t:
 * first..last frame, inclusive.  Disjoint moves stay separate (frames between
 * them are live animation).  Rule: a move is a death move when its name says
 * "death" or it ends in the monster's *_dead think; the checker re-derives the
 * table from the game source and fails on any difference. */
#pragma once

#include <stdbool.h>

/* Player model (src/game/m_player.h): crouched death 173..177
 * (FRAME_crdeath1..5), standing deaths 178..197 (FRAME_death101..308). */
#define MG_PLAYER_DEATH_FIRST   173
#define MG_PLAYER_DEATH_LAST    197

typedef struct {
    unsigned short first, last;
} mg_frames_t;

typedef struct {
    const char  *path;          /* model configstring, lower case */
    bool        dead_prop;      /* a static dead body: every frame is a corpse */
    int         num_deaths;
    mg_frames_t deaths[6];
} mg_actor_t;

static const mg_actor_t mg_actors[] = {
    { "models/monsters/berserk/tris.md2",     false, 2, { { 223, 235 }, { 236, 243 } } },
    { "models/monsters/bitch/tris.md2",       false, 2, { { 48, 59 }, { 60, 82 } } },
    { "models/monsters/boss1/tris.md2",       false, 1, { { 98, 121 } } },
    { "models/monsters/boss2/tris.md2",       false, 1, { { 132, 180 } } },
    { "models/monsters/boss3/jorg/tris.md2",  false, 1, { { 31, 80 } } },
    /* makron death3 (346..365) is never selected by m_boss32.c, but its
     * frames are the model's death301..320 poses. */
    { "models/monsters/boss3/rider/tris.md2", false, 2, { { 251, 345 }, { 346, 365 } } },
    { "models/monsters/brain/tris.md2",       false, 2, { { 123, 140 }, { 141, 145 } } },
    { "models/monsters/flipper/tris.md2",     false, 1, { { 104, 159 } } },
    { "models/monsters/float/tris.md2",       false, 1, { { 104, 116 } } },
    { "models/monsters/flyer/tris.md2",       false, 0, { { 0, 0 } } },  /* explodes, no body */
    { "models/monsters/gladiatr/tris.md2",    false, 1, { { 61, 82 } } },
    { "models/monsters/gunner/tris.md2",      false, 1, { { 190, 200 } } },
    { "models/monsters/hover/tris.md2",       false, 1, { { 162, 172 } } },
    { "models/monsters/infantry/tris.md2",    false, 3, { { 125, 144 }, { 145, 169 }, { 170, 178 } } },
    { "models/monsters/insane/tris.md2",      false, 2, { { 210, 226 }, { 245, 251 } } },
    { "models/monsters/medic/tris.md2",       false, 1, { { 147, 176 } } },
    { "models/monsters/mutant/tris.md2",      false, 2, { { 15, 23 }, { 24, 33 } } },
    { "models/monsters/parasite/tris.md2",    false, 1, { { 32, 38 } } },
    { "models/monsters/soldier/tris.md2",     false, 6, { { 272, 307 }, { 308, 342 }, { 343, 387 },
                                                          { 388, 440 }, { 441, 464 }, { 465, 474 } } },
    { "models/monsters/tank/tris.md2",        false, 1, { { 222, 253 } } },
    /* Static dead bodies placed by maps (g_misc.c). */
    { "models/deadbods/dude/tris.md2",        true,  0, { { 0, 0 } } },  /* misc_deadsoldier */
    { "models/monsters/commandr/tris.md2",    true,  0, { { 0, 0 } } },  /* monster_commander_body */
};

#define MG_NUM_ACTORS   ((int)(sizeof(mg_actors) / sizeof(mg_actors[0])))

static inline bool MG_PlayerFrameDead(unsigned frame)
{
    return frame >= MG_PLAYER_DEATH_FIRST && frame <= MG_PLAYER_DEATH_LAST;
}

/* 1-based registry index of a model path (ASCII case-insensitive), 0 = none. */
static inline int MG_ActorFromPath(const char *path)
{
    if (!path)
        return 0;
    for (int i = 0; i < MG_NUM_ACTORS; i++) {
        const char *a = mg_actors[i].path, *b = path;
        for (;; a++, b++) {
            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
            if (*a != cb)
                break;
            if (!*a)
                return i + 1;
        }
    }
    return 0;
}

static inline bool MG_ActorFrameDead(int actor, unsigned frame)
{
    if (actor < 1 || actor > MG_NUM_ACTORS)
        return false;
    const mg_actor_t *a = &mg_actors[actor - 1];
    if (a->dead_prop)
        return true;
    for (int i = 0; i < a->num_deaths; i++)
        if (frame >= a->deaths[i].first && frame <= a->deaths[i].last)
            return true;
    return false;
}
