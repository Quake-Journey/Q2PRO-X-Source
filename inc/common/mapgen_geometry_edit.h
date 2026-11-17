/*
 * MapGenGeometryEdit - what a fidelity below 100 actually does.
 *
 * The control the PO asked for runs from "a fork of q2dm1" to "nothing of
 * q2dm1 left". Above 0 every candidate still BEGINS as the donor's own
 * geometry, so the question this Module answers is not what to build but what
 * to change, in what order, and how far down that order a given fidelity is
 * allowed to go.
 *
 * Three properties make the number mean something rather than merely differ:
 *
 *   - the schedule is built ONCE from the donor and the seed, independent of
 *     the fidelity, so a lower fidelity receives a superset of the edits a
 *     higher one received. Contract 14.0 requires that nesting, and it is what
 *     lets a test say the control is monotonic instead of just noisy;
 *   - every operator is bounded and typed, owning named geometry, so an edit
 *     can be described, costed and undone;
 *   - every operator replaces a STRUCTURE with another structure that does
 *     the same job, and none of them moves a face that shares a plane with a
 *     neighbour. An earlier version could slide any structural plane outward.
 *     It could not open a sealed map - growing a solid only adds solid - and
 *     it was still wrong twice over: the seam where the moved face had been
 *     flush against its neighbour opened into a hairline crack right through
 *     the level, and a wall that thickened in the middle of a room read as a
 *     boulder somebody had left there. It changed the map without changing
 *     the architecture.
 *
 * What the operators can still do wrong is block a route, which is why the
 * compiled traversal gate is a separate and absolute check rather than a
 * property claimed here.
 */

#ifndef MAPGEN_GEOMETRY_EDIT_H
#define MAPGEN_GEOMETRY_EDIT_H

#include "common/mapgen_bsp.h"
#include "common/mapgen_geometry.h"

typedef enum {
    /* Every face carrying one texture takes another, so the map reads as the
       same architecture in a different material rather than as confetti. */
    MAPGEN_EDIT_RESKIN = 0,
    /* Withdrawn: a slab laid over a flight changes the heights a player moves
       between, and in q2dm1 those heights are the movement. Kept in the enum
       so a schedule recorded by an older build still reads. */
    MAPGEN_EDIT_STAIRS_RAMP,
    /* Or becomes a lift, built to the pattern of a func_plat the donor
       already has, so it moves like the map it came from. */
    MAPGEN_EDIT_STAIRS_LIFT,
    /* A pool rises and reaches somewhere it did not. Water seals nothing, so
       this cannot open the map. */
    MAPGEN_EDIT_FLOOD,
    /* Withdrawn: most of the donor's detail is the clip that smooths movement
       over its stairs, and one of them is a real wall the compiler will let go
       without a word, because detail never seals. */
    MAPGEN_EDIT_DROP_DETAIL,
    /* A lamp gets brighter or dimmer. Changes the whole feel of a room and
       cannot change its shape. */
    MAPGEN_EDIT_RELIGHT,
    /* Two of the donor's own pedestals trade what stands on them. */
    MAPGEN_EDIT_SWAP_ITEM,
    /*
     * A platform built against one wall of a room, with a step onto it.
     *
     * The first operator here that edits a piece of ARCHITECTURE rather than a
     * piece of a brush. Every other one moves a side, a texture or an entity,
     * and a side is not a piece of architecture: pushing one out by twenty
     * units makes the boulder the PO called a torchashchy valun, and doing it
     * four hundred times makes four hundred boulders and the same map.
     *
     * It ADDS solid, and adding solid cannot open a hole in a map. Pushing a
     * wall into the rock behind it is the edit a designer would make and it is
     * not safe with what can be asked here: the solid behind a face is often
     * the very brush being carved, so removing it takes away the only thing
     * that was there. Two attempts at it leaked the map at every fidelity
     * below a hundred.
     *
     * What it needs to check is the other direction - that the space it fills
     * was empty, that it does not bury the floor a player walks on, and that
     * what is left is still a room. The first two are asked of the donor here;
     * the third is the reachability gate's, which is why an edit is a
     * transaction that can be discarded.
     */
    MAPGEN_EDIT_ROOM_BLOCK,
    /*
     * A way between two rooms gets wider.
     *
     * The first operator here that REMOVES world solid, and the first that
     * changes how a player moves rather than what he walks around. It is
     * allowed now because the three things that made carving unsafe are in
     * place: a bundle that knows which ways out the rest of the map depends
     * on, a closure that knows what solid belongs to the thing being cut, and
     * a transaction that discards an attempt whose map came out open.
     *
     * Planned from a SOCKET, because that is a way through the segmentation
     * found and the bundle typed; a brush index is an accident of the compile.
     * Recorded as a plane, because an accepted edit may have dropped a brush
     * and moved every index after it.
     *
     * It declines unless every unit of the volume the face sweeps through is
     * rock in the compiled donor, and there is more rock beyond it than the
     * map needs to stay shut. Declining costs nothing; the compile and the
     * reachability gate remain the authority on what actually happened.
     */
    MAPGEN_EDIT_WIDEN_CONNECTOR,
    /*
     * A sealed room turns or is mirrored, in place.
     *
     * First in Codex's operator order, and the only structural operator that
     * cannot change connectivity at all: it is legal only when the transform
     * maps every one of the bundle's sockets onto a socket of the same kind,
     * so every way in and out stays exactly where it was and the neighbours
     * never learn anything happened. What changed is the architecture inside.
     *
     * It moves the bundle's own brushes and entities about the room's centre,
     * with their texture axes, their anchors and their ANGLES - a door that
     * kept its old facing after its room turned is a door into a wall.
     */
    MAPGEN_EDIT_TURN_BUNDLE,
    /*
     * One wall of a room goes back into the rock behind it.
     *
     * Third in Codex's order, and the widen's primitive applied to a WALL: a
     * wall is many brushes and they move together or not at all, because a
     * wall moved one brush at a time is a staircase and every step of it is a
     * face somebody sees.
     *
     * It asks of every side what the widen asks of one - enough brush behind
     * it, the volume belonging to this closure alone, nothing flush against
     * it - and it refuses a wall a way out passes through, because moving
     * that moves the doorway and where a doorway goes is the socket
     * operators' business.
     */
    MAPGEN_EDIT_RESHAPE_ROOM,
    /*
     * Two rooms of the same donor change places.
     *
     * The first operator that moves whole PIECES of a map about rather than
     * editing one in place. That is what makes a fork read as a
     * different arrangement of the donor rather than a patched copy of it.
     *
     * It creates and destroys nothing: two compatible bundles are disjoint
     * sets, and exchanging them is two translations. Compatible means nothing
     * outside them can tell - the same ways out in the same directions with
     * the same kinds, each one's air fitting where the other's was, both able
     * to carry their own shells, and no obligation lost.
     */
    MAPGEN_EDIT_SWAP_BUNDLES,
    /*
     * Three or more rooms of one donor change places at once.
     *
     * The swap's idea done to a CYCLE, and the answer to a band the swap
     * cannot reach: a permutation of two leaves a map that is still the
     * donor's arrangement with one pair exchanged, however many pairs are
     * spent, because each edit only ever moves two. A cycle rearranges the
     * arrangement.
     *
     * It creates and destroys nothing - N translations of N disjoint sets -
     * and it asks the swap's own question of every pair in the cycle, so
     * nothing outside the cycle can tell that anything moved.
     */
    MAPGEN_EDIT_RECOMPOSE_BUNDLES,
    MAPGEN_EDIT_KINDS
} mapgen_edit_kind_t;

const char *MapGenGeometryEdit_KindName(mapgen_edit_kind_t k);

typedef struct {
    uint8_t  kind;
    uint32_t target;      /* RESKIN: texture. STAIRS: staircase. FLOOD:    */
                          /* the pool's top face. DROP: brush.             */
    int32_t  amount;      /* RESKIN: replacement texture. FLOOD: units.    */
} mapgen_geometry_edit_t;

typedef struct mapgen_geometry_edit_plan_s mapgen_geometry_edit_plan_t;

/*
 * Build the whole ordered schedule for one donor and one seed.
 *
 * `donor_bsp` is what an operator's preconditions are tested against - whether
 * there is air beyond a face, and how much - so the plan is only as honest as
 * the compiled donor it was measured from.
 */
mapgen_geometry_result_t MapGenGeometryEdit_Plan(const mapgen_geometry_t *donor,
                                                 const mapgen_bsp_t *donor_bsp,
                                                 uint64_t seed,
                                                 mapgen_geometry_edit_plan_t **out);

/*
 * Which staircases the schedule is allowed to touch, as a bitmask.
 *
 * A staircase is the one operator whose safety cannot be argued from the
 * geometry alone: the steps of a flight built against the outer wall are part
 * of what seals the map, and a replacement that does not fill exactly the same
 * volume opens it to the void. So each one is COMPILED on its own, once, and
 * the ones that leak are struck out of every fidelity. Contract 27.0: propose
 * one typed edit, compile it, keep it only if every gate stays green.
 */
void     MapGenGeometryEdit_SetStairMask(mapgen_geometry_edit_plan_t *plan,
                                         uint64_t mask);
uint32_t MapGenGeometryEdit_NumStairs(const mapgen_geometry_edit_plan_t *plan);

/* Where one staircase stands. A replacement is allowed to change what is
   inside this box and nothing outside it, which is how the qualification pass
   tells a lift shaft from a hole in somebody else's wall. */
bool MapGenGeometryEdit_StairBounds(const mapgen_geometry_edit_plan_t *plan,
                                    uint32_t stair, float mins[3], float maxs[3]);

/* Apply nothing but one staircase, which is how that staircase gets its
   verdict. */
mapgen_geometry_result_t MapGenGeometryEdit_ApplyOneStair(const mapgen_geometry_edit_plan_t *plan,
                                                          mapgen_geometry_t *candidate,
                                                          const mapgen_geometry_t *donor,
                                                          uint32_t stair);

void     MapGenGeometryEdit_Free(mapgen_geometry_edit_plan_t *plan);
/*
 * Apply exactly ONE of the planned edits, by index.
 *
 * What a per-edit transaction needs and what the batch applier could never
 * offer: `out_changed` says whether the operator actually did anything, which
 * is not the same as whether it was asked to. An edit that declines - a
 * staircase the compiler struck out, a room too small for a platform - has
 * spent nothing, and a schedule that counted it would be counting air.
 */
mapgen_geometry_result_t MapGenGeometryEdit_ApplyOne(const mapgen_geometry_edit_plan_t *plan,
                                                     mapgen_geometry_t *candidate,
                                                     const mapgen_geometry_t *donor,
                                                     uint32_t index,
                                                     bool *out_changed);

/*
 * Where a planned widen is: the plane it will move and the point on it the
 * planner was looking at.
 *
 * A diagnostic, and the reason it is in the interface rather than in a printf:
 * a fixture that says "both flanks were widened" cannot be argued with until
 * somebody can see which two walls those were.
 */
bool MapGenGeometryEdit_WidenAt(const mapgen_geometry_edit_plan_t *plan,
                                uint32_t target, float normal[3], float *dist,
                                float center[3]);

/*
 * Which room a planned turn belongs to, and which turn it is.
 *
 * A diagnostic with the same reason as the widen's: "three turns were planned"
 * is not a finding until somebody can see which rooms they were for.
 */
bool MapGenGeometryEdit_TurnAt(const mapgen_geometry_edit_plan_t *plan,
                               uint32_t target, uint32_t *room,
                               uint32_t *quarter_turns, bool *mirror_x);

/* The i-th planned edit, so a caller can attempt them in its own order. */
const mapgen_geometry_edit_t *MapGenGeometryEdit_At(const mapgen_geometry_edit_plan_t *plan,
                                                    uint32_t index);

uint32_t MapGenGeometryEdit_Count(const mapgen_geometry_edit_plan_t *plan);
uint32_t MapGenGeometryEdit_CountOfKind(const mapgen_geometry_edit_plan_t *plan,
                                        mapgen_edit_kind_t kind);

/* How many of one kind a given fidelity would actually spend - which is what
   a report should say, rather than how many the schedule could have offered. */
uint32_t MapGenGeometryEdit_SpentOfKind(const mapgen_geometry_edit_plan_t *plan,
                                        int32_t fidelity,
                                        mapgen_edit_kind_t kind);

/*
 * Spend the schedule down to the requested fidelity, on a candidate that is
 * already a clone of the donor.
 *
 * `fidelity` is 0..100 and decides how much of the schedule runs: none of it
 * at 100, all of it at 0. `out_spent` receives how many edits were applied,
 * which is what the report shows and what a test compares between two
 * fidelities to prove the nesting.
 */
mapgen_geometry_result_t MapGenGeometryEdit_Apply(const mapgen_geometry_edit_plan_t *plan,
                                                  mapgen_geometry_t *candidate,
                                                  const mapgen_geometry_t *donor,
                                                  int32_t fidelity,
                                                  uint32_t *out_spent);

#endif /* MAPGEN_GEOMETRY_EDIT_H */
