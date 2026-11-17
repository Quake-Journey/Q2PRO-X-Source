/*
 * MapGenTransaction - one edit at a time, and the map is never half-edited.
 *
 * Contract 17, and the binding ruling of 2026-09-02. The generator has been
 * planning a batch, applying all of it to one candidate, and compiling once at
 * the end. That is not a transaction however the outer sequence is named: there
 * is no accepted-candidate chain, no per-edit evidence, no actual cost, and
 * nothing to discard when one edit of two hundred is the one that broke the
 * map. It is also why cosmetic edits eat the budget - nothing measures what an
 * edit was worth, so nothing can prefer the ones that are worth something.
 *
 * So:
 *
 *     TryApplyTypedEdit(accepted candidate, typed edit)
 *         -> a new accepted candidate
 *          | a rejection, with a reason and the evidence for it
 *
 * and the last accepted candidate is IMMUTABLE. A rejected edit leaves it byte
 * for byte as it was; that is a property this asserts about itself rather than
 * one a caller has to trust.
 *
 * --- what one attempt does ------------------------------------------------
 *
 *   1. clone the last accepted candidate;
 *   2. apply exactly ONE typed edit to the clone;
 *   3. write it and compile it in a job directory created empty for this
 *      attempt;
 *   4. run every hard gate on what came out;
 *   5. measure what it cost and how far it moved the divergence;
 *   6. retain it or throw it away, atomically.
 *
 * Every step can refuse, and a refusal is a result rather than an error: an
 * operator that proposes an edit which would open the map has done its job by
 * proposing it, and this has done its job by not keeping it.
 *
 * --- what it costs --------------------------------------------------------
 *
 * A compile per attempt, and that is not an implementation detail to be
 * optimised away. The whole finding that made this necessary was that a batch
 * of edits compiles once and nobody can say which of them did what.
 */

#ifndef MAPGEN_TRANSACTION_H
#define MAPGEN_TRANSACTION_H

#include <stdbool.h>
#include <stdint.h>

#include "common/mapgen_divergence.h"
#include "common/mapgen_geometry_edit.h"
#include "common/mapgen_reach.h"
#include "mapgen_compiler.h"

typedef enum {
    MAPGEN_TXN_OK = 0,
    MAPGEN_TXN_ERR_ARGS,
    MAPGEN_TXN_ERR_MEMORY,
    MAPGEN_TXN_ERR_DONOR,
    MAPGEN_TXN_ERR_JOB_ROOT,
    /*
     * The donor's own geometry did not survive being written, compiled and
     * read back. Nothing can be measured against a reference that is not
     * there, so this is where a run stops rather than at the first edit.
     */
    MAPGEN_TXN_ERR_BASELINE
} mapgen_transaction_result_t;

const char *MapGenTransaction_ResultName(mapgen_transaction_result_t r);

/*
 * Why an attempt did not become the accepted candidate.
 *
 * Each of these is a different thing to do about it, which is the reason they
 * are not one code: an edit the operator could not apply says nothing about
 * the map, an edit that leaked says the operator is unsafe, and an edit that
 * changed nothing says the schedule is spending its budget on air.
 */
typedef enum {
    MAPGEN_TXN_ACCEPTED = 0,
    MAPGEN_TXN_REJECTED_NOT_APPLIED,   /* the operator declined it          */
    MAPGEN_TXN_REJECTED_WRITE,
    MAPGEN_TXN_REJECTED_COMPILE,       /* including a leak                  */
    MAPGEN_TXN_REJECTED_UNPLAYABLE,
    MAPGEN_TXN_REJECTED_NO_EFFECT,     /* compiled, playable, moved nothing */
    MAPGEN_TXN_REJECTED_OVERSHOT,      /* past the target it was aiming at  */
    /*
     * It left a surface a compiler cannot build cleanly - a face cut away to
     * nothing, planes enclosing nothing, or a vertex stranded in the middle of
     * a neighbour's edge. Refused before the compile, because the compiler
     * will build the crack rather than complain about it.
     */
    MAPGEN_TXN_REJECTED_SURFACE
} mapgen_transaction_verdict_t;

const char *MapGenTransaction_VerdictName(mapgen_transaction_verdict_t v);

typedef struct {
    mapgen_edit_kind_t kind;
    uint32_t           target;
    int32_t            amount;
} mapgen_typed_edit_t;

/*
 * One line of the ledger: what was attempted, what happened, and what it was
 * worth. `divergence_after` is the whole candidate's divergence from the
 * donor, and `divergence_delta` is what this one edit moved it by - which is
 * the actual cost vector the schedule has never had.
 */
typedef struct {
    mapgen_typed_edit_t          edit;
    mapgen_transaction_verdict_t verdict;
    mapcompile_result_t          compile_result;

    uint32_t divergence_after;
    int32_t  divergence_delta;
    uint32_t brushes_after;
    uint32_t compile_ms;

    /* Surfaces a compiler cannot build cleanly, counted on what the edit left
       BEFORE it was written out - which is why a refusal on this ground has no
       compile time and no BSP hash against it. */
    uint32_t faults_after;

    char     bsp_sha256[MAPCOMPILE_SHA256_HEX];
} mapgen_transaction_step_t;

typedef struct mapgen_transaction_s mapgen_transaction_t;

/*
 * Open a transaction over a donor. The accepted candidate starts as the
 * donor's own geometry, which is the only starting point that makes fidelity
 * 100 exactly zero by construction rather than by tolerance.
 *
 * `job_root` must exist; each attempt gets a fresh directory beneath it.
 * `moddir` is the frozen material mirror the compiler reads.
 *
 * Opening also builds the BASELINE: the donor's own geometry, written and
 * compiled with nothing applied to it, in `job_root/baseline`. Every
 * divergence afterwards is measured against that and not against the file the
 * donor arrived in, because no two compilers agree on how to split a surface
 * or where to put a leaf boundary, and a fidelity-100 run - which applies
 * nothing - was being told it had changed fifty-six permille of q2dm1. What
 * the number has to answer is how much the EDITS changed, and the compiler is
 * not an edit.
 *
 * A donor whose own geometry does not survive that round trip is refused here
 * rather than blamed on the first edit.
 */
mapgen_transaction_result_t
MapGenTransaction_Begin(const char *donor_bsp, const char *job_root,
                        const char *map_name, const char *moddir,
                        const mapcompile_adapter_t *adapter,
                        uint64_t seed, mapgen_transaction_t **out);

void MapGenTransaction_Free(mapgen_transaction_t *txn);

/*
 * What this run is aiming at, and how close is close enough.
 *
 * Without it a transaction takes every edit that moves the divergence at all,
 * which is how fidelity 90 asked for a hundred permille, was handed a hundred
 * and fifty-one by an edit nobody could refuse, and failed the band at the
 * very end with every compile already paid for.
 *
 * With it, an attempt whose result lands past `target + tolerance` is
 * discarded as REJECTED_OVERSHOT and the schedule tries the next edit, which
 * may be smaller. A transaction with no band set behaves exactly as before: a
 * qualification run that wants the number rather than a verdict is not aiming
 * at anything.
 */
void MapGenTransaction_SetBand(mapgen_transaction_t *txn, uint32_t target,
                               uint32_t tolerance);

/*
 * Attempt one typed edit. Returns the verdict and fills `step`.
 *
 * On acceptance the transaction's candidate and its compiled artifact advance;
 * on any rejection they do not move at all.
 */
mapgen_transaction_verdict_t
MapGenTransaction_Try(mapgen_transaction_t *txn, const mapgen_typed_edit_t *edit,
                      mapgen_transaction_step_t *step);

/*
 * Build what it is holding, without applying anything.
 *
 * Fidelity 100 spends no edits, and a run that spent none would otherwise hand
 * back the donor's own file: correct about the geometry and wrong about the
 * product, because the path of the map you were given is not a map you made,
 * and every gate downstream would be judging the donor.
 *
 * Writes, compiles and gates the accepted candidate exactly as an attempt
 * does. On success the accepted artifact becomes its own; on failure nothing
 * moves, as with any other attempt.
 */
mapgen_transaction_verdict_t
MapGenTransaction_Materialise(mapgen_transaction_t *txn,
                              mapgen_transaction_step_t *step);

/* The plan the transaction offers, in the order it means to spend it. */
const mapgen_geometry_edit_plan_t *
MapGenTransaction_Plan(const mapgen_transaction_t *txn);

/* Where the accepted candidate stands now. */
uint32_t MapGenTransaction_Divergence(const mapgen_transaction_t *txn);
uint32_t MapGenTransaction_Accepted(const mapgen_transaction_t *txn);
/*
 * The floor every attempt is held to: surfaces of the DONOR that a compiler
 * cannot build cleanly. An edit may not add to it.
 */
uint32_t MapGenTransaction_DonorFaults(const mapgen_transaction_t *txn);

/*
 * Build the reference on its own: the donor's own geometry, written and
 * compiled with nothing applied to it, in `job_root/baseline`.
 *
 * A transaction does this when it opens. Fidelity zero has no transaction and
 * needs the same file for the same reason, so it is a function rather than a
 * private step - two ways of producing the reference would be two references.
 */
bool MapGenTransaction_BuildBaseline(const char *donor_bsp,
                                     const char *job_root,
                                     const char *map_name, const char *moddir,
                                     const mapcompile_adapter_t *adapter,
                                     char out_path[MAPCOMPILE_MAX_PATH],
                                     char out_sha256[MAPCOMPILE_SHA256_HEX]);

/* The compiled baseline every divergence is measured against, and its hash. */
const char *MapGenTransaction_BaselineBsp(const mapgen_transaction_t *txn);
const char *MapGenTransaction_BaselineSha256(const mapgen_transaction_t *txn);

uint32_t MapGenTransaction_Attempted(const mapgen_transaction_t *txn);
const char *MapGenTransaction_AcceptedBsp(const mapgen_transaction_t *txn);

/*
 * The canonical digest of the accepted candidate.
 *
 * What makes "immutable between attempts" checkable instead of promised: it is
 * taken before every attempt and again after, and a rejection that moved it is
 * a defect in the transaction itself.
 */
uint64_t MapGenTransaction_AcceptedDigest(const mapgen_transaction_t *txn);

/* How many times a rejected attempt left the accepted candidate different from
   how it found it. Anything but zero means this module is broken. */
uint32_t MapGenTransaction_Violations(const mapgen_transaction_t *txn);
const mapgen_reach_report_t *
MapGenTransaction_Reach(const mapgen_transaction_t *txn);

/* The ledger, one line per attempt, in the order they were attempted. */
uint32_t MapGenTransaction_Steps(const mapgen_transaction_t *txn);
const mapgen_transaction_step_t *
MapGenTransaction_Step(const mapgen_transaction_t *txn, uint32_t i);

#endif /* MAPGEN_TRANSACTION_H */
