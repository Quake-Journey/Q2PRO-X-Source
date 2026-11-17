/*
Q2PRO-X - the ONE GL state-bits diff (engine-free).

The renderer caches the last applied glStateBits_t in gls.state_bits and
applies only the XOR difference.  Passes that touch raw GL must invalidate
that cache; the historical way was `gls.state_bits = ~0`, which is NOT an
"unknown" state: `bits ^ ~0` is `~bits`, so every bit the next draw REQUESTS
is absent from the diff and its physical state is assumed to be already
correct.  After the Contact receiver stamp physically enabled the depth test,
a reflection draw requesting GLS_DEPTHTEST_DISABLE was skipped (Codex review
2026-08-29 section 4.1).

Contract: GLS_STATE_INVALID is a validity sentinel, and the diff against it
is ALL bits.  Every direct diff consumer (state.c, shader.c, legacy.c) goes
through GL_StateDiff; every invalidation goes through GL_InvalidateStateBits.
*/
#ifndef GL_STATE_DIFF_H
#define GL_STATE_DIFF_H

#include <stdint.h>
#include <stdbool.h>

#define GLS_STATE_INVALID   (~(uint64_t)0)

static inline bool GL_StateCacheValid(uint64_t cached)
{
    return cached != GLS_STATE_INVALID;
}

/* Bits whose physical state must be (re)applied for `requested`. */
static inline uint64_t GL_StateDiff(uint64_t cached, uint64_t requested)
{
    if (!GL_StateCacheValid(cached))
        return ~(uint64_t)0;
    return cached ^ requested;
}

#endif /* GL_STATE_DIFF_H */
