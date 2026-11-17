/*
 * MapGenDivergence - how much of the donor's architecture a candidate changed.
 *
 * Contract 14.0.1. Every version of the specification before 2026-09-01 set a
 * maximum divergence and no minimum, so an untouched donor satisfied 90, 50 and
 * even 0 - which is the map the PO was handed three times running. The fault
 * was in the specification, and the fix is a TARGET:
 *
 *     target_divergence_permille = 10 * (100 - F)
 *
 * At fidelity 100 that is exactly zero. Below 100 it is not, so a candidate
 * that changed no architecture fails however faithful its texture axes are.
 *
 * --- measured on the compiled candidate, never counted from edits ----------
 *
 * A count of operators says what the generator TRIED. Two operators that undo
 * each other, an operator that landed on a wall nobody can see, and an operator
 * that ran twice on the same staircase all raise that count and change nothing.
 * So this reads two compiled BSPs and compares what is actually in them.
 *
 * --- what counts, and what deliberately does not --------------------------
 *
 * The unit is a thirty-two unit cell of the map that carries donor
 * architecture: solid, a visible surface, a floor, or a place a player goes.
 * The divergence is the fraction of those cells the candidate changed, counted
 * ONCE however many ways it changed them - that is what "deduplicated union"
 * means, and it is why an operator run twice on one staircase contributes what
 * one run of it does.
 *
 * A reskin, a relight and a texture swap contribute exactly zero, and not by a
 * rule that excludes them: material and lighting are not in any axis, so there
 * is nothing for them to move.
 *
 * Moving a SPAWN or a pickup out of a room does move the motif axis, because
 * what kind of place a room is includes whether a player starts there and
 * whether there is anything in it. Swapping one weapon for another does not.
 */

#ifndef MAPGEN_DIVERGENCE_H
#define MAPGEN_DIVERGENCE_H

#include <stdbool.h>
#include <stdint.h>

#include "common/mapgen_bsp.h"

/* The lattice. The same thirty-two units the reachability search calls one
   place and the demo corpus quantises onto, so the three can be talked about
   together. */
#define MAPGEN_DIVERGENCE_CELL   32.0f
#define MAPGEN_DIVERGENCE_MAX_CELLS 8388608u

typedef enum {
    MAPGEN_DIVERGENCE_OK = 0,
    MAPGEN_DIVERGENCE_ERR_ARGS,
    MAPGEN_DIVERGENCE_ERR_MEMORY,
    MAPGEN_DIVERGENCE_ERR_TOO_LARGE,
    MAPGEN_DIVERGENCE_ERR_NO_DONOR_STRUCTURE
} mapgen_divergence_result_t;

const char *MapGenDivergence_ResultName(mapgen_divergence_result_t r);

typedef struct {
    /* The donor-bound cells each axis found, and how many of them changed.
       They overlap on purpose: a wall that moved changes its solid, its
       surface and the floor beside it, and the aggregate counts it once. */
    uint32_t solid_cells,    solid_changed;
    uint32_t surface_cells,  surface_changed;
    uint32_t vertical_cells, vertical_changed;
    uint32_t route_cells,    route_changed;
    uint32_t motif_cells,    motif_changed;

    uint32_t solid_permille;
    uint32_t surface_permille;
    uint32_t vertical_permille;
    uint32_t route_permille;
    uint32_t motif_permille;

    /* The deduplicated union over every axis that was measured. */
    uint32_t donor_cells;
    uint32_t changed_cells;
    uint32_t aggregate_permille;

    /*
     * Which axes actually ran.
     *
     * Routes cost a full reachability exploration of both maps and are asked
     * for. Motifs read the sealed bundles of both maps, which is the axis that
     * answers "is this the same architecture" - a room that grew by a tenth is
     * the same kind of room, and one that gained a way out is not.
     *
     * An axis that did not run is reported as NOT MEASURED and never as zero,
     * because zero is a claim.
     */
    bool     routes_measured;
    bool     motifs_measured;

    uint32_t fidelity;
    uint32_t target_permille;
    bool     within_band;      /* within 50 permille of the target          */
    bool     complete;         /* every axis of 14.0.1 was measured         */
} mapgen_divergence_t;

/*
 * Compare two compiled maps.
 *
 * `fidelity` is 0..100 and only sets the target the result is judged against;
 * it does not change what is measured. `measure_routes` runs the reachability
 * search over both maps, which is minutes rather than seconds.
 */
mapgen_divergence_result_t MapGenDivergence_Measure(
    const mapgen_bsp_t *donor, const mapgen_bsp_t *candidate,
    uint32_t fidelity, bool measure_routes, mapgen_divergence_t *out);

/* 10 * (100 - F), and nothing else is allowed to define it. */
uint32_t MapGenDivergence_Target(uint32_t fidelity);

#endif /* MAPGEN_DIVERGENCE_H */
