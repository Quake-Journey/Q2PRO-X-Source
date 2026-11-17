/*
 * MapGenReach - where a player can actually get, and get back from.
 *
 * The question contract 18.3 asks is not "is this place reachable". A player
 * can always reach the bottom of a pit. It is "having reached it, is there a
 * way back to where everyone else is", and that is a question about a DIRECTED
 * graph over states a real player can occupy.
 *
 * So the states come from the engine's own movement: each one is a place a
 * simulated player came to rest, and each edge is a burst of input that was
 * actually run and actually arrived. Nothing here decides that a rise of
 * eighteen is a step or that a gap of ninety is a jump - the engine decides,
 * by moving.
 *
 * Movers are explicit rather than physical. A door or a lift is a state the
 * world can be in, and a route through one exists when the player can reach
 * the thing that operates it and the swept volume clears; that is a separate
 * layer over this one, and it is why an edge carries what it depended on.
 */

#ifndef MAPGEN_REACH_H
#define MAPGEN_REACH_H

#include <stdbool.h>
#include <stdint.h>

#include "common/mapgen_bsp.h"
#include "common/mapgen_certificate.h"

typedef enum {
    MAPGEN_REACH_OK = 0,
    MAPGEN_REACH_ERR_ARGS,
    MAPGEN_REACH_ERR_MEMORY,
    MAPGEN_REACH_ERR_NO_SPAWNS,
    MAPGEN_REACH_ERR_BOUND,
    MAPGEN_REACH_ERR_TOO_LARGE
} mapgen_reach_result_t;

const char *MapGenReach_ResultName(mapgen_reach_result_t r);

/*
 * Bounds, so an exploration of a hostile map cannot decide how long it runs or
 * how much it allocates.
 */
#define MAPGEN_REACH_MAX_STATES     262144u
#define MAPGEN_REACH_MAX_EDGES      2097152u
#define MAPGEN_REACH_MAX_SPAWNS     1024u
/* How far apart two resting places have to be to be different places. Below
   this they are the same spot reached by two routes, and merging them is what
   keeps the graph from growing without bound along a corridor. */
#define MAPGEN_REACH_CELL           32.0f

typedef struct {
    float    origin[3];
    bool     from_spawn;      /* a player starts here                        */
    bool     hazard;          /* standing here is lethal - a terminal state  */
    bool     liquid;
    /*
     * The verdict, per place, so a failure can be walked to rather than
     * counted. A caller that only learns "one thousand one hundred and
     * ninety-six" has to go looking; one that can print the first few with
     * their degrees can see in a line whether they are a real pocket in the
     * map or a place the exploration could not leave for reasons of its own.
     */
    bool     reachable;       /* a player can get here from a start          */
    bool     can_return;      /* ... and get back to one                     */
    uint32_t out_degree;      /* moves that leave here                       */
    uint32_t in_degree;       /* moves that arrive                           */
} mapgen_reach_state_t;

typedef struct mapgen_reach_s mapgen_reach_t;

typedef struct {
    uint32_t states;
    uint32_t edges;
    uint32_t spawns;
    uint32_t spawns_stranded;   /* a start that cannot reach the others      */
    uint32_t component;         /* states in the spawns' own component       */
    uint32_t reachable;         /* states a player can get to from a start   */
    uint32_t trapped;           /* ... and cannot get back from              */
    uint32_t trapped_lethal;    /* of those, the ones that kill              */
    float    worst_trap[3];
    uint32_t movers;            /* doors, lifts, trains and buttons           */
    uint32_t movers_open;       /* ... that a player can get open             */
    uint32_t movers_inoperable; /* ... that nothing in the map can ever fire  */
    uint32_t rounds;            /* explorations run: one per world that a
                                   button made different from the last        */
    uint32_t items;             /* weapons, armour, ammo and health           */
    uint32_t items_unreachable; /* ... that no player can pick up             */
    /*
     * Of the items, the ones ordinary locomotion cannot touch and an
     * authoritative special traversal can - each with a replayed witness
     * against THIS compiled map.
     *
     * Codex, 2026-09-02: reachability stays absolute and "reachable" means
     * through an accepted Quake II mechanism rather than through walking.
     * An item that is neither ordinarily reachable nor witnessed counts in
     * `items_unreachable` and fails the map.
     */
    uint32_t items_special;
    float    worst_item[3];

    /*
     * Landmarks: the places the map is built around.
     *
     * A room holding a player start, a pickup, or the deck of a machine that
     * carries one. Not an annotation - those are derived from the compiled map
     * the same way everything else here is, so the gate works on a donor
     * nobody has described.
     */
    uint32_t landmarks;
    uint32_t landmarks_unreachable;
    float    worst_landmark[3];
} mapgen_reach_report_t;

/*
 * Explore a compiled map with the engine's movement and report what a player
 * can do in it.
 *
 * `budget` bounds the work: the exploration stops opening new states once it
 * has that many, and says so by returning ERR_TOO_LARGE rather than by
 * quietly reporting a smaller map than there is.
 */
mapgen_reach_result_t MapGenReach_Explore(const mapgen_bsp_t *bsp,
                                          uint32_t budget,
                                          mapgen_reach_t **out);

void MapGenReach_Free(mapgen_reach_t *reach);

const mapgen_reach_report_t *MapGenReach_Report(const mapgen_reach_t *reach);

/*
 * Why each pickup that ordinary movement missed is still reachable.
 *
 * One certificate per special traversal the search witnessed, in the order it
 * found them, with the geometry filled in and the identity left empty - the
 * search knows where things are and nothing about hashes. Whoever compiled the
 * candidate stamps them.
 *
 * `items_special` is how many there are; this is what they were.
 */
const mapgen_certificate_set_t *
MapGenReach_Certificates(const mapgen_reach_t *reach);

/*
 * The physics those certificates were written under, as a hash.
 *
 * The constants the special traversal is computed from, in a fixed order:
 * change one and every certificate written before the change stops matching,
 * which is what makes a stale certificate detectable rather than plausible.
 * Not the source text, which changes when a comment does, and not a version
 * number somebody has to remember to bump.
 */
void MapGenReach_PhysicsSha256(char out[65]);
uint32_t MapGenReach_NumStates(const mapgen_reach_t *reach);
const mapgen_reach_state_t *MapGenReach_State(const mapgen_reach_t *reach,
                                              uint32_t index);

/*
 * THE PRODUCT VERDICT. Every absolute condition, and none of them optional.
 *
 * Every player start shares one component; every place a player can get to
 * that will not kill him has a way back; every pickup can be walked onto;
 * every landmark is in the safe component; and nothing in the map is a machine
 * that nothing can operate.
 *
 * There is deliberately no way to ask for a subset. A gate a caller can forget
 * is a gate that gets forgotten, and the one thing this must never do is
 * return a publishable success for a map that failed a check nobody ran.
 */
bool MapGenReach_Passed(const mapgen_reach_report_t *report);

/*
 * CONNECTIVITY ONLY, and NOT a product verdict.
 *
 * Named, so it cannot be mistaken for the one above. It asks whether players
 * can reach each other and get back, and nothing else - which is the question
 * to ask of a DONOR, because maps people play do not satisfy the rest: all
 * three of ours put a few pickups where ordinary movement cannot reach them,
 * q2dm1 having two on a pedestal a hundred and four units up, which is the
 * height a rocket jump gets you. Rocket jumping is a weapon and not movement.
 *
 * Anything this accepts is a survey result. It is not publishable and no
 * product path may use it.
 */
bool MapGenReach_ConnectivityOnly(const mapgen_reach_report_t *report);

#define MAPGEN_REACH_MAX_ITEMS 512u

#endif /* MAPGEN_REACH_H */
