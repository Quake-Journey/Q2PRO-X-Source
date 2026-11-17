/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_jobs.c — persistent worker-thread pool for AVFX parallel
 * candidate generation.
 *
 * See `avfx_jobs.h` for the public API.  Implementation:
 *   - One thread per worker; threads sleep on `cv_dispatch` when
 *     idle.  Main thread sets up the slice ranges then signals all
 *     workers.  Workers run their slice and decrement `pending`,
 *     signalling `cv_done` when the last one finishes.  Main waits
 *     on `cv_done` until all complete.
 *   - `AVFX_Jobs_Init` reads cvars to pick worker count.  -1 = auto:
 *     `max(1, logical_cpus - 2)`, capped at AVFX_JOBS_MAX_WORKERS.
 *   - On Windows, optional P-core preference via
 *     `GetLogicalProcessorInformationEx(RelationProcessorCore)` and
 *     `SetThreadIdealProcessorEx` for affinity hints.
 *
 * No global mutable state outside this TU.  Workers run only the
 * `avfx_job_fn` the caller passed; everything else (cvars, stats,
 * Com_Printf, renderer arrays) stays main-thread.
 */

#include "client.h"
#include "avfx_jobs.h"
#include "common/cvar.h"
#include "common/common.h"
#include "system/system.h"
#include "system/pthread.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define AVFX_JOBS_MAX_WORKERS  16

extern cvar_t *cl_avfx_cpu_workers;
extern cvar_t *cl_avfx_cpu_affinity;
extern cvar_t *cl_avfx_cpu_ecores;

typedef struct {
    pthread_t       thread;
    int             worker_id;
    bool            running;
    /* Per-worker assignment for the current job. */
    int             slice_lo;
    int             slice_hi;
    /* Per-worker timing (microseconds spent in the last slice). */
    uint64_t        last_us;
    /* P/E core hint (Windows) — -1 if not assigned. */
    int             preferred_cpu;
} avfx_worker_t;

static avfx_worker_t  g_workers[AVFX_JOBS_MAX_WORKERS];
static int            g_worker_count;
static bool           g_pool_initialised;
static bool           g_shutdown_requested;
static avfx_job_fn    g_current_fn;
static void          *g_current_user;
static int            g_pending;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv_dispatch = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_cv_done     = PTHREAD_COND_INITIALIZER;
static uint64_t        g_last_total_us;
/* Round 6 TZ #4 (P2 worker pool v2): additional telemetry */
static uint64_t        g_last_wall_us;
static uint64_t        g_last_max_us;
static int             g_last_active_count;

/* ---- topology / affinity helpers ---- */

#ifdef _WIN32
typedef struct {
    int cpu_index;
    int efficiency_class;     /* higher = more powerful (P-core) */
    int smt_sibling_group;    /* shared logical processors */
} win_logical_cpu_t;

static int                      g_win_cpu_count;
static win_logical_cpu_t        g_win_cpus[64];

/* Build a flat list of logical CPUs with efficiency class + SMT
 * sibling group from `GetLogicalProcessorInformationEx`.  Best effort;
 * if the API fails or no efficiency info, all CPUs treated equally. */
static void avfx_jobs_query_topology_win(void)
{
    g_win_cpu_count = 0;

    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    if (len == 0) return;

    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *buf = malloc(len);
    if (!buf) return;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, buf, &len)) {
        free(buf);
        return;
    }

    int next_smt_group = 0;
    BYTE *p = (BYTE *)buf;
    BYTE *end = p + len;
    while (p < end) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *info =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)p;
        if (info->Relationship == RelationProcessorCore) {
            /* EfficiencyClass added in Windows 10.  Older mingw
             * headers may not declare it — read it via a compatible
             * struct overlay so the build succeeds.  Field offset
             * is stable: PROCESSOR_RELATIONSHIP starts with Flags,
             * EfficiencyClass, Reserved[20], GroupCount, GroupMask. */
            int eff = ((const BYTE *)&info->Processor)[1];     /* byte 1 */
            for (DWORD g = 0; g < info->Processor.GroupCount; g++) {
                KAFFINITY mask = info->Processor.GroupMask[g].Mask;
                for (int b = 0; b < 64; b++) {
                    if (mask & (((KAFFINITY)1) << b)) {
                        if (g_win_cpu_count < (int)(sizeof(g_win_cpus) / sizeof(g_win_cpus[0]))) {
                            win_logical_cpu_t *c = &g_win_cpus[g_win_cpu_count++];
                            c->cpu_index = b;     /* assumes single CPU group; >64 handled by skipping */
                            c->efficiency_class = eff;
                            c->smt_sibling_group = next_smt_group;
                        }
                    }
                }
            }
            next_smt_group++;
        }
        p += info->Size;
    }
    free(buf);
}

static int avfx_jobs_pcore_threshold(void)
{
    /* Hybrid CPUs (Intel 12th+/Snapdragon X) report different
     * efficiency classes per core.  P-cores have the HIGHEST
     * EfficiencyClass.  Find the max and treat anything below as
     * E-core. */
    int max_eff = 0;
    for (int i = 0; i < g_win_cpu_count; i++) {
        if (g_win_cpus[i].efficiency_class > max_eff)
            max_eff = g_win_cpus[i].efficiency_class;
    }
    return max_eff;
}
#endif

/* Assign a preferred CPU to each worker.  P-cores first (preferring
 * physical, then SMT siblings), then E-cores if `cl_avfx_cpu_ecores`
 * permits.  Best effort — if topology unknown, no affinity hint. */
static void avfx_jobs_assign_affinities(int worker_count)
{
    for (int i = 0; i < worker_count; i++)
        g_workers[i].preferred_cpu = -1;

#ifdef _WIN32
    if (g_win_cpu_count == 0) avfx_jobs_query_topology_win();
    if (g_win_cpu_count == 0) return;

    int ecores_mode = cl_avfx_cpu_ecores
                    ? cl_avfx_cpu_ecores->integer
                    : 1;
    int p_threshold = avfx_jobs_pcore_threshold();

    /* Build ordered candidate list:
     *   pass 1: P-cores, one per SMT sibling group (physical)
     *   pass 2: P-cores, remaining (SMT siblings)
     *   pass 3: E-cores (if ecores_mode > 0)
     *   pass 4: any unused logical CPU (if ecores_mode == 2)
     * Skip CPU 0 — leave for main/render thread. */
    int candidates[64];
    int cand_count = 0;
    bool used_smt[64] = { false };

    /* pass 1: physical P-cores */
    for (int i = 0; i < g_win_cpu_count; i++) {
        win_logical_cpu_t *c = &g_win_cpus[i];
        if (c->cpu_index == 0) continue;
        if (c->efficiency_class < p_threshold) continue;
        if (used_smt[c->smt_sibling_group]) continue;
        if (cand_count >= 64) break;
        candidates[cand_count++] = c->cpu_index;
        used_smt[c->smt_sibling_group] = true;
    }
    /* pass 2: SMT-sibling P-cores */
    for (int i = 0; i < g_win_cpu_count; i++) {
        win_logical_cpu_t *c = &g_win_cpus[i];
        if (c->cpu_index == 0) continue;
        if (c->efficiency_class < p_threshold) continue;
        bool already = false;
        for (int j = 0; j < cand_count; j++) if (candidates[j] == c->cpu_index) { already = true; break; }
        if (already) continue;
        if (cand_count >= 64) break;
        candidates[cand_count++] = c->cpu_index;
    }
    /* pass 3: E-cores */
    if (ecores_mode > 0) {
        for (int i = 0; i < g_win_cpu_count; i++) {
            win_logical_cpu_t *c = &g_win_cpus[i];
            if (c->cpu_index == 0) continue;
            if (c->efficiency_class >= p_threshold) continue;
            if (cand_count >= 64) break;
            candidates[cand_count++] = c->cpu_index;
        }
    }

    int affinity_active = cl_avfx_cpu_affinity
                        ? cl_avfx_cpu_affinity->integer
                        : 1;
    if (affinity_active) {
        for (int i = 0; i < worker_count && i < cand_count; i++) {
            g_workers[i].preferred_cpu = candidates[i];
        }
    }
#else
    (void)worker_count;
#endif
}

#ifdef _WIN32
static void avfx_jobs_apply_thread_affinity_win(int cpu)
{
    if (cpu < 0) return;
    PROCESSOR_NUMBER pn;
    memset(&pn, 0, sizeof(pn));
    pn.Group  = 0;
    pn.Number = (BYTE)cpu;
    SetThreadIdealProcessorEx(GetCurrentThread(), &pn, NULL);
}
#endif

/* ---- worker thread ---- */

static void *avfx_worker_main(void *arg)
{
    avfx_worker_t *w = (avfx_worker_t *)arg;

#ifdef _WIN32
    avfx_jobs_apply_thread_affinity_win(w->preferred_cpu);
#endif

    pthread_mutex_lock(&g_lock);
    while (!g_shutdown_requested) {
        /* Wait for a job to be assigned (slice_hi > slice_lo means
         * we have work).  When woken, recheck shutdown. */
        while (!g_shutdown_requested && w->slice_hi <= w->slice_lo) {
            pthread_cond_wait(&g_cv_dispatch, &g_lock);
        }
        if (g_shutdown_requested) break;

        avfx_job_fn fn   = g_current_fn;
        void       *user = g_current_user;
        int         lo   = w->slice_lo;
        int         hi   = w->slice_hi;

        pthread_mutex_unlock(&g_lock);

        uint64_t t0 = Sys_Microseconds();
        if (fn) fn(user, w->worker_id, lo, hi);
        w->last_us = Sys_Microseconds() - t0;

        pthread_mutex_lock(&g_lock);
        /* Mark slice consumed so next dispatch loop doesn't re-run. */
        w->slice_lo = w->slice_hi;
        if (--g_pending == 0)
            pthread_cond_signal(&g_cv_done);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ---- public API ---- */

int AVFX_Jobs_GetWorkerCount(void)
{
    return g_pool_initialised ? g_worker_count : 0;
}

void AVFX_Jobs_Init(void)
{
    /* If already initialised, shut down first so cvar changes
     * (worker count, affinity, ecores) take effect. */
    if (g_pool_initialised) AVFX_Jobs_Shutdown();

    int requested = cl_avfx_cpu_workers
                  ? cl_avfx_cpu_workers->integer
                  : -1;
    int target = 0;
    if (requested == 0) {
        target = 0;     /* explicit single-thread fallback */
    } else if (requested > 0) {
        target = requested;
    } else {
        /* Auto: leave 2 cores for main/render, cap at MAX. */
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int logical = (int)si.dwNumberOfProcessors;
#else
        int logical = 4;     /* conservative fallback */
#endif
        target = logical - 2;
        if (target < 1) target = 1;
    }
    if (target > AVFX_JOBS_MAX_WORKERS) target = AVFX_JOBS_MAX_WORKERS;
    if (target < 0) target = 0;
    g_worker_count = target;

    if (g_worker_count == 0) {
        g_pool_initialised = true;     /* enable single-thread API */
        return;
    }

    avfx_jobs_assign_affinities(g_worker_count);

    g_shutdown_requested = false;
    g_pending = 0;
    g_current_fn = NULL;
    g_current_user = NULL;
    g_last_total_us = 0;

    for (int i = 0; i < g_worker_count; i++) {
        avfx_worker_t *w = &g_workers[i];
        w->worker_id = i;
        w->slice_lo  = 0;
        w->slice_hi  = 0;
        w->last_us   = 0;
        w->running   = true;
        if (pthread_create(&w->thread, NULL, avfx_worker_main, w) != 0) {
            Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_JOBS, "failed to create worker %d\n", i);
            w->running = false;
            g_worker_count = i;
            break;
        }
    }
    g_pool_initialised = true;
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_JOBS, "%d worker(s) running\n", g_worker_count);
}

void AVFX_Jobs_Shutdown(void)
{
    if (!g_pool_initialised) return;

    if (g_worker_count > 0) {
        pthread_mutex_lock(&g_lock);
        g_shutdown_requested = true;
        pthread_cond_broadcast(&g_cv_dispatch);
        pthread_mutex_unlock(&g_lock);

        for (int i = 0; i < g_worker_count; i++) {
            if (g_workers[i].running) {
                pthread_join(g_workers[i].thread, NULL);
                g_workers[i].running = false;
            }
        }
    }
    g_pool_initialised = false;
    g_worker_count = 0;
}

void AVFX_Jobs_RunRange(avfx_job_fn fn, void *user, int total)
{
    /* Back-compat: behave as before — workers only, no main-thread
     * assist, no min-items clamp.  Existing callers (foam) keep
     * their inline single-thread fallback. */
    if (!fn || total <= 0)             return;
    if (!g_pool_initialised)            return;
    if (g_worker_count == 0)            return;     /* caller must fallback */

    uint64_t t_wall0 = Sys_Microseconds();

    pthread_mutex_lock(&g_lock);

    g_current_fn   = fn;
    g_current_user = user;
    g_pending      = g_worker_count;

    int per     = total / g_worker_count;
    int rem     = total - per * g_worker_count;
    int cursor  = 0;
    for (int i = 0; i < g_worker_count; i++) {
        int lo = cursor;
        int hi = lo + per + (i < rem ? 1 : 0);
        if (hi > total) hi = total;
        g_workers[i].slice_lo = lo;
        g_workers[i].slice_hi = hi;
        g_workers[i].last_us  = 0;
        cursor = hi;
        if (lo >= hi) {
            /* Empty slice — count it as already done. */
            g_pending--;
        }
    }
    pthread_cond_broadcast(&g_cv_dispatch);

    while (g_pending > 0)
        pthread_cond_wait(&g_cv_done, &g_lock);

    g_current_fn   = NULL;
    g_current_user = NULL;

    /* Roll up timing for diagnostics. */
    uint64_t sum_us = 0;
    uint64_t max_us = 0;
    for (int i = 0; i < g_worker_count; i++) {
        sum_us += g_workers[i].last_us;
        if (g_workers[i].last_us > max_us)
            max_us = g_workers[i].last_us;
    }
    g_last_total_us     = sum_us;
    g_last_max_us       = max_us;
    g_last_active_count = g_worker_count;

    pthread_mutex_unlock(&g_lock);

    g_last_wall_us = Sys_Microseconds() - t_wall0;
}

/* Round 6 TZ #4 (P2 worker pool v2): RunRangeEx with adaptive
 * worker count + main-thread assist + honest telemetry. */
void AVFX_Jobs_RunRangeEx(avfx_job_fn fn, void *user, int total,
                          int min_items_per_worker)
{
    if (!fn || total <= 0) return;
    if (!g_pool_initialised) return;
    if (min_items_per_worker < 1) min_items_per_worker = 1;

    uint64_t t_wall0 = Sys_Microseconds();

    /* Decide how many workers to wake.  +1 implicit for main-thread
     * assist.  Total participants = active_workers + 1. */
    int possible_workers = total / min_items_per_worker;     /* floor */
    if (possible_workers < 1) possible_workers = 1;
    int active_workers = (possible_workers > g_worker_count)
                       ? g_worker_count : possible_workers;
    if (active_workers < 0) active_workers = 0;

    /* Single-thread path: pool disabled OR work too small to split.
     * Run inline on main with worker_id=-1. */
    if (g_worker_count == 0 || active_workers <= 0) {
        uint64_t t0 = Sys_Microseconds();
        fn(user, -1, 0, total);
        uint64_t us = Sys_Microseconds() - t0;
        g_last_total_us     = us;
        g_last_max_us       = us;
        g_last_active_count = 1;
        g_last_wall_us      = Sys_Microseconds() - t_wall0;
        return;
    }

    /* Plan slices: total split across (active_workers + 1) parts.
     * Slice 0 → main; slices 1..active → workers. */
    int total_parts = active_workers + 1;
    int per         = total / total_parts;
    int rem         = total - per * total_parts;

    int main_lo = 0;
    int main_hi = per + (0 < rem ? 1 : 0);
    int cursor  = main_hi;

    pthread_mutex_lock(&g_lock);

    g_current_fn   = fn;
    g_current_user = user;
    g_pending      = active_workers;

    for (int i = 0; i < g_worker_count; i++) {
        if (i < active_workers) {
            int slice_idx = i + 1;
            int lo = cursor;
            int hi = lo + per + (slice_idx < rem ? 1 : 0);
            if (hi > total) hi = total;
            g_workers[i].slice_lo = lo;
            g_workers[i].slice_hi = hi;
            g_workers[i].last_us  = 0;
            cursor = hi;
            if (lo >= hi) g_pending--;     /* empty slice — already done */
        } else {
            /* Idle worker — leave slice empty so it stays parked. */
            g_workers[i].slice_lo = 0;
            g_workers[i].slice_hi = 0;
            g_workers[i].last_us  = 0;
        }
    }
    pthread_cond_broadcast(&g_cv_dispatch);
    pthread_mutex_unlock(&g_lock);

    /* Main-thread assist: run our slice in parallel with workers. */
    uint64_t main_us = 0;
    if (main_lo < main_hi) {
        uint64_t mt0 = Sys_Microseconds();
        fn(user, -1, main_lo, main_hi);
        main_us = Sys_Microseconds() - mt0;
    }

    /* Wait for workers to finish their slices. */
    pthread_mutex_lock(&g_lock);
    while (g_pending > 0)
        pthread_cond_wait(&g_cv_done, &g_lock);

    g_current_fn   = NULL;
    g_current_user = NULL;

    /* Telemetry roll-up — main counts as a participant. */
    uint64_t sum_us = main_us;
    uint64_t max_us = main_us;
    for (int i = 0; i < active_workers; i++) {
        sum_us += g_workers[i].last_us;
        if (g_workers[i].last_us > max_us)
            max_us = g_workers[i].last_us;
    }
    g_last_total_us     = sum_us;
    g_last_max_us       = max_us;
    g_last_active_count = active_workers + 1;     /* +1 for main */

    pthread_mutex_unlock(&g_lock);

    g_last_wall_us = Sys_Microseconds() - t_wall0;
}

uint64_t AVFX_Jobs_LastJobTotalUs(void) { return g_last_total_us; }
uint64_t AVFX_Jobs_LastJobWallUs(void)  { return g_last_wall_us; }
uint64_t AVFX_Jobs_LastJobMaxUs(void)   { return g_last_max_us; }
int      AVFX_Jobs_LastJobActiveCount(void) { return g_last_active_count; }
