/*
 * MapGenPipeline - a candidate becomes a map, or it does not.
 *
 * Generate, compile, validate, measure - as ONE thing with one verdict, which
 * is what contract 17 means by a transaction. The pieces have all existed
 * separately for a while and that is precisely the problem: a caller that ran
 * them in order would have to decide for itself what counts as success, and
 * every caller would decide slightly differently. There is one place that
 * decides, and it is this.
 *
 * --- what "it worked" means -----------------------------------------------
 *
 * All four of these, and a failure at any point stops the rest:
 *
 *   the generator wrote a candidate;
 *   the compiler produced a map, judged from artifacts and not exit codes -
 *     no leak, no missing material, the right format, and something in it;
 *   the compiled map is PLAYABLE - every player start in one component, and
 *     nothing a player can reach and not leave that will not kill him;
 *   and it diverged from its donor by as much as the fidelity asked for.
 *
 * The last one is the reason a near-copy is a failure. A candidate that
 * compiles perfectly and is q2dm1 again is not a fork, and for three rounds
 * that is exactly what was handed over.
 *
 * --- retained or discarded ------------------------------------------------
 *
 * Nothing here publishes. A verdict and a job directory come back, and what to
 * do with them belongs to whoever asked - because "keep it" and "throw it
 * away" are decisions about a Project and a lineage, and this does not know
 * about either.
 */

#ifndef MAPGEN_PIPELINE_H
#define MAPGEN_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>

#include "common/mapgen_divergence.h"
#include "common/mapgen_certificate.h"
#include "common/mapgen_synthesis.h"
#include "common/mapgen_generate.h"
#include "common/mapgen_reach.h"
#include "mapgen_compiler.h"

typedef enum {
    MAPGEN_PIPELINE_OK = 0,
    /*
     * Everything a product run asks was asked and passed, except that this run
     * was told not to hold the candidate to its target band. The artifact is
     * not publishable and this is not OK; it is a measurement.
     */
    MAPGEN_PIPELINE_DIAGNOSTIC,
    MAPGEN_PIPELINE_ERR_ARGS,
    MAPGEN_PIPELINE_ERR_GENERATE,
    /*
     * The donor's own geometry could not be written, compiled and read back,
     * so there is no reference to measure anything against. The first compile
     * a run does is this one, which is why a compiler that leaks or writes
     * nothing arrives here rather than at an edit.
     */
    MAPGEN_PIPELINE_ERR_BASELINE,
    /*
     * Fidelity zero, and the chain that invents a map produced none: no
     * snapshot to learn from, a manifest the target cannot resolve, or every
     * attempt the recipe allowed refused. The report says which.
     */
    MAPGEN_PIPELINE_ERR_SYNTHESIS,
    MAPGEN_PIPELINE_ERR_COMPILE,
    MAPGEN_PIPELINE_ERR_UNPLAYABLE,
    MAPGEN_PIPELINE_ERR_TOO_LIKE_THE_DONOR,
    MAPGEN_PIPELINE_ERR_CHANGED_TOO_MUCH,

    /*
     * Nobody measured it.
     *
     * The donor would not load, the oracle failed, or it ran with an axis
     * missing. A candidate that passes because nothing checked it is the exact
     * shape of the defect this whole path exists to prevent, so an unmeasured
     * candidate is refused rather than waved through.
     */
    MAPGEN_PIPELINE_ERR_NOT_MEASURED,

    /*
     * The schedule ran out and the target was still short.
     *
     * Codex's VARIATION_TARGET_UNREACHABLE. The alternative is handing over a
     * candidate that is the donor with paint on it, which a maximum with no
     * minimum permitted three times running and which the PO rejected three
     * times running. The report says how much was missing and what was tried,
     * so the answer to "why is this map not different enough" is a number and
     * a list rather than a shrug.
     */
    MAPGEN_PIPELINE_ERR_TARGET_UNREACHABLE,
    MAPGEN_PIPELINE_ERR_MEMORY
} mapgen_pipeline_result_t;

const char *MapGenPipeline_ResultName(mapgen_pipeline_result_t r);

typedef struct {
    mapgen_generate_request_t generate;

    /*
     * Where the compiler looks for materials.
     *
     * The job-local read-only mirror derived from the frozen target manifest,
     * never a live or ambient baseq2 lookup - contract 5.6, and also the only
     * way two runs of one request can be compared at all. The pipeline does
     * not choose it: a caller that has not frozen a manifest has not got one,
     * and should not be handed a default that quietly works.
     */
    char                      moddir[MAPCOMPILE_MAX_PATH];
    char                      basedir[MAPCOMPILE_MAX_PATH];

    mapcompile_profile_t      profile;
    mapcompile_format_t       format;
    int                       threads;
    uint32_t                  stage_timeout_ms;
    uint32_t                  max_log_bytes;
    uint64_t                  disk_budget_bytes;

    /* How many places the reachability search may open before it gives up and
       says the answer is about part of the map. */
    uint32_t                  reach_budget;
    /*
     * A qualification run that wants the NUMBER rather than a verdict.
     *
     * The divergence band is otherwise mandatory, like the compile, the
     * reachability, the items, the landmarks and the movers, and there is
     * deliberately no field for turning any of those off. This one is stated
     * the way round it is because a zeroed request must be the fully gated
     * one: it used to be `require_band`, so a caller who never heard of the
     * band got a product OK for a candidate nobody had measured against its
     * target. A gate a caller can forget is a gate that gets forgotten.
     *
     * A run that sets it does not produce a publishable artifact and does not
     * say OK. It says MAPGEN_PIPELINE_DIAGNOSTIC, which is a different word.
     */
    bool                      diagnostic_no_band;

    /*
     * How many edits the transaction may attempt.
     *
     * Every attempt is a real compile, so this is the wall-clock budget in the
     * only unit that means anything. Zero asks for the schedule's own length,
     * which on a map the size of q2dm1 is a couple of hundred compiles - an
     * honest number rather than a comfortable one.
     */
    uint32_t                  max_attempts;

    /*
     * Fidelity ZERO only: what was learned, and what the target can resolve.
     *
     * There is no donor geometry to fork at zero, so the candidate is built
     * out of a snapshot - and out of the frozen target manifest, because a map
     * that names a material the target does not have is a map nobody can load.
     * Above zero these are ignored: the donor's own geometry is the input and
     * a statistics-driven room would be the rejected delivery again.
     */
    char                      snapshot[MAPCOMPILE_MAX_PATH];
    char                      manifest[MAPCOMPILE_MAX_PATH];
    int32_t                   scale;      /* 0 compact .. 3 very large */
    int32_t                   goal;       /* mapgen_goal_t             */
} mapgen_pipeline_request_t;

typedef struct {
    mapgen_generate_report_t  generated;
    mapcompile_report_t       compiled;
    mapgen_reach_report_t     reach;
    mapgen_divergence_t       divergence;

    /* How far each stage got, so a failure says where rather than only that. */
    bool                      wrote_candidate;
    bool                      compiled_a_map;
    bool                      measured_reach;
    bool                      measured_divergence;

    char                      map_path[MAPCOMPILE_MAX_PATH];
    char                      bsp_path[MAPCOMPILE_MAX_PATH];

    /*
     * The SHA-256 of the baseline every divergence was measured against: the
     * donor's own geometry through this compiler with nothing applied. A run's
     * numbers cannot be checked without knowing what they were measured
     * against, and it is not the donor's own file.
     */
    char                      baseline_bsp[MAPCOMPILE_SHA256_HEX];

    /*
     * Why each pickup ordinary movement could not reach is still reachable.
     *
     * Stamped with the identity of the artifact that was actually judged, so a
     * reader can tell whether the account in front of them is about the map in
     * front of them. Written beside the map as well, because a report that
     * outlives the process is the point.
     */
    mapgen_certificate_set_t  certificates;

    /* What the fidelity-zero chain built, when that is the path taken. */
    mapgen_synthesis_report_t synthesis;
    bool                      synthesised;

    /*
     * Where the budget went.
     *
     * One line per verdict rather than a count of successes, because the
     * question this path exists to answer is why a fork came back looking like
     * its donor, and the answer is always in the refusals: the operators that
     * declined, and the edits that compiled, stayed playable and moved
     * nothing at all.
     */
    uint32_t                  attempted;
    uint32_t                  accepted;
    uint32_t                  by_verdict[8];
    uint32_t                  reached_permille;
    uint32_t                  missing_permille;
} mapgen_pipeline_report_t;

/*
 * Run the whole thing in `job_dir`, which must exist and must be empty.
 *
 * `adapter` launches the compiler; production hands it the real one and the
 * qualification harness a fake process. `report` is always written when it is
 * given, including on failure.
 */
/*
 * Told where the run has got to, as it gets there.
 *
 * `percent` is of the whole run and `what` is a short phrase in the product's
 * own words - "compiling the donor", "checking the map" - because the caller
 * that shows it to a player has no vocabulary of its own for the inside of a
 * pipeline.
 *
 * Optional: a caller that passes NULL gets exactly the behaviour every caller
 * had before this existed. It is never called from another thread.
 */
typedef void (*mapgen_pipeline_progress_fn)(void *user, uint32_t percent,
                                            const char *what);

mapgen_pipeline_result_t MapGenPipeline_Run(const char *donor_bsp,
                                            const char *job_dir,
                                            const char *map_name,
                                            const mapcompile_adapter_t *adapter,
                                            const mapgen_pipeline_request_t *request,
                                            mapgen_pipeline_report_t *report,
                                            mapgen_pipeline_progress_fn progress,
                                            void *progress_user);

#endif /* MAPGEN_PIPELINE_H */
