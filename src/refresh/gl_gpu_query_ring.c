/* Q2PRO-X - GPU timer query ring bookkeeping (see the header). */
#include "gl_gpu_query_ring.h"

int gpu_query_slot_issue(gpu_query_slot_t *s, unsigned frame)
{
    for (int r = 0; r < GPU_QUERY_RING; r++) {
        const int idx = (int)((frame + (unsigned)r) % GPU_QUERY_RING);
        gpu_query_entry_t *e = &s->ring[idx];
        if (e->issued)
            continue;
        e->issued = true;
        e->issue_frame = frame;
        e->work = 0;
        s->pending++;
        return idx;
    }
    s->skipped_issues++;
    return -1;
}

void gpu_query_slot_set_work(gpu_query_slot_t *s, int ring, int work)
{
    if (ring >= 0 && ring < GPU_QUERY_RING)
        s->ring[ring].work = work;
}

void gpu_query_slot_harvest(gpu_query_slot_t *s, unsigned frame,
                            gpu_query_available_fn available,
                            gpu_query_result_fn result, void *ctx)
{
    unsigned oldest_age = 0;
    for (int r = 0; r < GPU_QUERY_RING; r++) {
        gpu_query_entry_t *e = &s->ring[r];
        if (!e->issued)
            continue;
        if (available(ctx, r)) {
            s->last_ns = result(ctx, r);
            s->last_ready_frame = frame;
            s->last_issue_frame = e->issue_frame;
            s->last_work = e->work;
            s->results++;
            e->issued = false;
            if (s->pending)
                s->pending--;
            continue;
        }
        s->unavailable_events++;
        if (frame - e->issue_frame > oldest_age)
            oldest_age = frame - e->issue_frame;
    }
    s->oldest_pending_age = oldest_age;
}
