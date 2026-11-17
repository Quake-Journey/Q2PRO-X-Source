/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_jobs.h — persistent worker-thread pool for AVFX parallel
 * candidate generation.  Phase 1 of the parallel-rain optimization
 * TZ (`tz_2026-05-04_avfx_cpu_parallel_rain_generation_ru.md`).
 *
 * Design constraints (from TZ):
 *   - Workers live from `AVFX_Jobs_Init()` to `AVFX_Jobs_Shutdown()`,
 *     not per-frame.
 *   - Workers sleep on a condition variable when idle.
 *   - Workers do NOT touch renderer global arrays (`r_entities`,
 *     `r_particles`, `r_avfx_overlays`, etc.) directly.  They write
 *     thread-local output buffers; the main thread merges and calls
 *     `V_AddEntity` / `V_AddParticle` / `V_AddAvfxOverlay`.
 *   - Workers do NOT call cvar reads, `Com_Printf`, or mutate
 *     `avfx_stats` directly.  All such state is main-thread only.
 *   - Legacy collision APIs with global scratch (`CM_BoxTrace`) are NOT called
 *     from workers.  The renderer may use the audited read-only,
 *     stack-context `CM_PointTraceStatic` for independent visibility batches.
 *
 * Phase 1 ships only the pool plumbing.  Phase 2 will assign actual
 * AVFX candidate-generation passes to workers.
 */

#pragma once

#include "shared/shared.h"

/* Job function signature.  Called by a worker thread.
 * `user`     — caller's opaque pointer (per-job context).
 * `worker_id` — index of the worker executing this slice [0, N-1].
 * `slice_lo` — first index of the slice (inclusive).
 * `slice_hi` — last index of the slice (exclusive). */
typedef void (*avfx_job_fn)(void *user, int worker_id, int slice_lo, int slice_hi);

/* Initialise pool.  Reads `cl_avfx_cpu_workers`,
 * `cl_avfx_cpu_affinity`, `cl_avfx_cpu_ecores` cvars (registered by
 * AVFX init).  Idempotent — call again to re-read cvars / resize. */
void AVFX_Jobs_Init(void);

/* Stop and join all worker threads.  Call on client shutdown.
 * Idempotent — safe even if pool was never initialised. */
void AVFX_Jobs_Shutdown(void);

/* Currently-active worker count, including 0 if disabled or 1 if
 * single-threaded fallback. */
int AVFX_Jobs_GetWorkerCount(void);

/* Parallel-for: partition `[0, total)` into N slices, dispatch to
 * each worker, and wait for all to complete.  Returns immediately
 * (without dispatching) if total <= 0 or if the pool is configured
 * for single-threaded fallback (worker count = 0).
 *
 * Behaviour with worker count = 0: caller should fall back to the
 * single-thread inline path on its own.  This function does NOT
 * silently run the job on the calling thread.
 *
 * Behaviour with worker count = 1: dispatches one slice to the
 * single worker and waits.  Caller's main thread is idle during
 * the call. */
void AVFX_Jobs_RunRange(avfx_job_fn fn, void *user, int total);

/* Diagnostic — total time (microseconds) workers spent in the most
 * recently dispatched job, summed across all workers.  0 if no job
 * has run yet.  For perf telemetry. */
uint64_t AVFX_Jobs_LastJobTotalUs(void);

/* Round 6 TZ #4 (P2 worker pool v2 2026-05-06): adaptive parallel-for
 * with main-thread assist + per-job grain control.
 *
 *   `min_items_per_worker` — minimum elements assigned per worker.
 *     Used to clamp active worker count: e.g., total=128 +
 *     min_items=64 ⇒ at most 2 workers participate (rest stay
 *     asleep), avoiding the dispatch overhead of waking 16 threads
 *     for trivial workloads.  Range [1, total].
 *
 *   Main-thread assist: main thread takes one slice and runs it in
 *     parallel with the workers, then waits for workers.  This
 *     gives a real (active+1)-way speedup instead of (active)-way
 *     with main idle.  Worker_id=-1 is passed to fn() when the
 *     main thread runs its slice (callers can use this if they
 *     want main-only fallbacks).
 *
 *   Behaviour with worker count = 0: runs fn() inline on main,
 *     active=1.  Caller doesn't need its own fallback path.
 *
 *   Behaviour with worker count > 0 and total >= min_items:
 *     splits into (active+1) slices, dispatches `active` workers,
 *     main does slice 0 in parallel, joins.
 *
 *   Telemetry recorded per-call (read via getters below):
 *     - wall time (real elapsed for the dispatch + join)
 *     - sum of all participant slice times (main + workers)
 *     - max single participant time (slowest leg)
 *     - active participant count (workers + 1 for main)
 */
void AVFX_Jobs_RunRangeEx(avfx_job_fn fn, void *user, int total,
                          int min_items_per_worker);

/* Real wall time of last dispatch+join in microseconds. */
uint64_t AVFX_Jobs_LastJobWallUs(void);

/* Slowest single participant slice time (max of main + worker_us). */
uint64_t AVFX_Jobs_LastJobMaxUs(void);

/* Number of participants (workers + 1 if main assisted) in last job. */
int AVFX_Jobs_LastJobActiveCount(void);
