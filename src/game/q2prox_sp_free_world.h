/* Free World - local single-player only.
 *
 * PO, 2026-08-18: "мне не нравится что монстры стоят пока не увидят игрока или
 * пока их не укусит змея! ... пусть ходят туда сюда (не бегают) - куда глаза
 * глядят туда пусть и идут".
 *
 * Off by default.  When on, a monster that is idle, has no enemy and has no
 * level-designed patrol simply WALKS - it never runs, never acquires anything it
 * would not have acquired anyway, and never touches scripted work: an ambush
 * monster (AI_STAND_GROUND), a combat point, a `combattarget` and a path-corner
 * patrol are all left exactly as the level author wrote them.
 */
#ifndef Q2PROX_SP_FREE_WORLD_H
#define Q2PROX_SP_FREE_WORLD_H

/* g_local.h has no include guard in this tree: every consumer includes it
 * first, exactly as the other q2prox_sp_* headers assume. */
typedef struct edict_s edict_t;

void Q2PX_FreeWorld_Init(void);
/* True when this monster should wander this think instead of standing still. */
bool Q2PX_FreeWorld_ShouldWander(edict_t *self);
/* One walking step "wherever it is looking", with a bounded random turn when the
 * way is blocked or the current heading has been held long enough. */
void Q2PX_FreeWorld_Wander(edict_t *self, float dist);
/* A noise the PLAYER made - a shot, a landing, a door he opened.  Idle monsters
 * within earshot that are not already facing it turn to look, and get one
 * ordinary sight test while they are turned that way.  No-op unless Free World
 * is on. */
void Q2PX_FreeWorld_NoteNoise(edict_t *who, const vec3_t where);
/* Console read-out row. */
void Q2PX_FreeWorld_Info(void);

#endif
