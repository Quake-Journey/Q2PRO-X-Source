/*
Q2PRO-X - GPU timer query ring bookkeeping (engine-free).

One slot = one timed pass; each slot owns GPU_QUERY_RING query objects.  The
ring never discards or reuses a query whose result is not yet available: a
GPU queue delayed by more than the ring length simply stops issuing new
queries for that slot (counted) until a result arrives, and the last ready
sample keeps its age so a reader can tell "fresh" from "stale".
(Codex review 2026-08-29 section 2.1; fixture leg gpu_query_backlog.)
*/
#ifndef GL_GPU_QUERY_RING_H
#define GL_GPU_QUERY_RING_H

#include <stdint.h>
#include <stdbool.h>

#define GPU_QUERY_RING 4

typedef struct {
    bool     issued;            /* query in flight, result not harvested  */
    unsigned issue_frame;       /* frame the query was issued on          */
    int      work;              /* draw batches recorded inside the scope */
} gpu_query_entry_t;

typedef struct {
    gpu_query_entry_t ring[GPU_QUERY_RING];
    unsigned last_ns;           /* last READY result                       */
    unsigned last_ready_frame;  /* frame the last ready result was read   */
    unsigned last_issue_frame;  /* frame of the last ready result's issue */
    int      last_work;
    unsigned pending;           /* queries in flight                       */
    unsigned oldest_pending_age;/* frames since the oldest in-flight issue */
    unsigned unavailable_events;/* harvest attempts that found no result   */
    unsigned skipped_issues;    /* frames where no free query existed      */
    unsigned results;           /* ready results harvested                 */
} gpu_query_slot_t;

/* Pick a free ring index for a new query on `frame`; -1 (and a counted skip)
 * when every query of the slot is still in flight. */
int  gpu_query_slot_issue(gpu_query_slot_t *s, unsigned frame);
void gpu_query_slot_set_work(gpu_query_slot_t *s, int ring, int work);

/* Harvest: `available(ctx, ring)` answers whether the query result is ready;
 * `result(ctx, ring)` returns it in nanoseconds.  Ready queries are consumed
 * in issue order; an unavailable query stays pending with its metadata. */
typedef bool     (*gpu_query_available_fn)(void *ctx, int ring);
typedef unsigned (*gpu_query_result_fn)(void *ctx, int ring);
void gpu_query_slot_harvest(gpu_query_slot_t *s, unsigned frame,
                            gpu_query_available_fn available,
                            gpu_query_result_fn result, void *ctx);

#endif /* GL_GPU_QUERY_RING_H */
