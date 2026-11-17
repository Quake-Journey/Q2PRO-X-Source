/*
Q2PRO-X 1.6 PCE-1 - persistent fan-geometry cache of the Player Contact
surface pass: an open-addressed key table over a size-class slot arena.

Engine-free on purpose (stdint/stdbool/string only): the SAME translation
unit is linked by the refresh module and by tools/pce1_freeze_triangle_fixture.c,
so the fixture proves the shipped table, not a copy of it (Codex review
2026-08-29, sections 1.1 / 1.2 / 5).

Contracts:
  - a lookup probes past TOMBSTONE slots and stops only at a NEVER_USED slot
    (a deleted entry must never hide a live colliding key);
  - a freed arena range is reused only after the GPU work that may still read
    it has completed: the caller retires ranges against a submitted GPU serial
    and supplies the last COMPLETED serial to every allocation; the cache
    never waits and never overwrites an in-flight range (forced_waits == 0 by
    construction);
  - allocation with no completed range and no arena space returns -1 and the
    caller streams the fan (counted as alloc_fallbacks).
*/
#ifndef AVFX_CONTACT_GEO_CACHE_H
#define AVFX_CONTACT_GEO_CACHE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define CC_GEO_ENTRIES     16384
#define CC_GEO_PROBE       64
#define CC_GEO_CLASSES     5
#define CC_GEO_FREE_MAX    8192
#define CC_GEO_GC_INTERVAL 8u      /* frames between sweeps               */
#define CC_GEO_GC_IDLE     8u      /* frames unused before an entry dies  */

enum {
    CC_GEO_NEVER_USED = 0,
    CC_GEO_LIVE       = 1,
    CC_GEO_TOMBSTONE  = 2
};

typedef struct {
    uint64_t key;
    int      first, count;
    unsigned last_frame;        /* LRU stamp: frame at last use             */
    int      cls;               /* size class of the arena slot             */
    uint8_t  state;             /* CC_GEO_NEVER_USED / LIVE / TOMBSTONE     */
} cc_geo_entry_t;

typedef struct {
    int      first;
    uint64_t retire_serial;     /* GPU serial that must complete before reuse */
} cc_geo_free_t;

typedef struct {
    unsigned hits, misses, tombstones_live, probe_len_max;
    unsigned uploads, evictions, alloc_fallbacks, forced_waits;
    unsigned pending_retire;    /* queued ranges whose serial is not complete */
    uint64_t oldest_retire_age; /* submit_serial - oldest pending retire     */
} cc_geo_diag_t;

typedef struct {
    cc_geo_entry_t entries[CC_GEO_ENTRIES];
    cc_geo_free_t  free_q[CC_GEO_CLASSES][CC_GEO_FREE_MAX];
    int            free_head[CC_GEO_CLASSES], free_count[CC_GEO_CLASSES];
    int            class_verts[CC_GEO_CLASSES];
    int            arena_verts, arena_used;
    cc_geo_diag_t  diag;
} cc_geo_cache_t;

void cc_geo_cache_init(cc_geo_cache_t *c, int arena_verts,
                       const int class_verts[CC_GEO_CLASSES]);
int  cc_geo_cache_class_for(const cc_geo_cache_t *c, int need_verts);

/* Live entry for `key`, or NULL.  Probes through tombstones. */
cc_geo_entry_t *cc_geo_cache_lookup(cc_geo_cache_t *c, uint64_t key,
                                    unsigned frame);

/* Retire the entry's arena range against `retire_serial` (the serial of the
 * last GPU submission that may read it) and tombstone the slot. */
void cc_geo_cache_release(cc_geo_cache_t *c, cc_geo_entry_t *e,
                          uint64_t retire_serial);

/* Arena range of class `cls`: a retired range whose serial has completed
 * (retire_serial <= completed_serial), else fresh arena, else -1. */
int  cc_geo_cache_alloc(cc_geo_cache_t *c, int cls, uint64_t completed_serial);

/* Slot for a NEW key.  Reuses the first tombstone on the probe chain (after
 * proving the key is not live further along it), else NEVER_USED, else the
 * least recently used live entry in the probe window (released against
 * `retire_serial`).  Always returns a slot. */
cc_geo_entry_t *cc_geo_cache_slot(cc_geo_cache_t *c, uint64_t key,
                                  unsigned frame, uint64_t retire_serial);

/* Every CC_GEO_GC_INTERVAL frames: release entries idle for CC_GEO_GC_IDLE. */
void cc_geo_cache_gc(cc_geo_cache_t *c, unsigned frame, uint64_t retire_serial);

/* Refresh the pending-retire diagnostics against the completed serial. */
void cc_geo_cache_poll(cc_geo_cache_t *c, uint64_t submit_serial,
                       uint64_t completed_serial);

#endif /* AVFX_CONTACT_GEO_CACHE_H */
