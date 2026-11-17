/*
Q2PRO-X 1.6 PCE-1 - persistent fan-geometry cache (see the header).
Engine-free; linked by the refresh module and by the freeze/triangle fixture.
*/
#include "avfx_contact_geo_cache.h"
#include <string.h>

void cc_geo_cache_init(cc_geo_cache_t *c, int arena_verts,
                       const int class_verts[CC_GEO_CLASSES])
{
    memset(c, 0, sizeof(*c));
    c->arena_verts = arena_verts;
    for (int i = 0; i < CC_GEO_CLASSES; i++)
        c->class_verts[i] = class_verts[i];
}

int cc_geo_cache_class_for(const cc_geo_cache_t *c, int need_verts)
{
    for (int i = 0; i < CC_GEO_CLASSES; i++)
        if (need_verts <= c->class_verts[i])
            return i;
    return -1;
}

static void cc_geo_note_probe_(cc_geo_cache_t *c, unsigned len)
{
    if (len > c->diag.probe_len_max)
        c->diag.probe_len_max = len;
}

cc_geo_entry_t *cc_geo_cache_lookup(cc_geo_cache_t *c, uint64_t key,
                                    unsigned frame)
{
    const unsigned idx = (unsigned)(key % CC_GEO_ENTRIES);
    for (unsigned i = 0; i < CC_GEO_PROBE; i++) {
        cc_geo_entry_t *e = &c->entries[(idx + i) % CC_GEO_ENTRIES];
        if (e->state == CC_GEO_NEVER_USED) {
            cc_geo_note_probe_(c, i + 1);
            c->diag.misses++;
            return NULL;            /* the only legal end of a chain */
        }
        if (e->state == CC_GEO_LIVE && e->key == key) {
            cc_geo_note_probe_(c, i + 1);
            e->last_frame = frame;
            c->diag.hits++;
            return e;
        }
        /* TOMBSTONE or a different live key: keep probing. */
    }
    cc_geo_note_probe_(c, CC_GEO_PROBE);
    c->diag.misses++;
    return NULL;
}

void cc_geo_cache_release(cc_geo_cache_t *c, cc_geo_entry_t *e,
                          uint64_t retire_serial)
{
    if (!e || e->state != CC_GEO_LIVE)
        return;
    if (e->cls >= 0 && e->cls < CC_GEO_CLASSES
        && c->free_count[e->cls] < CC_GEO_FREE_MAX) {
        const int tail = (c->free_head[e->cls] + c->free_count[e->cls])
                       % CC_GEO_FREE_MAX;
        c->free_q[e->cls][tail].first = e->first;
        c->free_q[e->cls][tail].retire_serial = retire_serial;
        c->free_count[e->cls]++;
    }
    e->key = 0;
    e->cls = -1;
    e->count = 0;
    e->state = CC_GEO_TOMBSTONE;
    c->diag.tombstones_live++;
}

int cc_geo_cache_alloc(cc_geo_cache_t *c, int cls, uint64_t completed_serial)
{
    if (cls < 0 || cls >= CC_GEO_CLASSES)
        return -1;
    if (c->free_count[cls] > 0) {
        /* The queue is FIFO by retirement, so the head is the oldest retire:
         * if it has not completed, nothing behind it has either. */
        const cc_geo_free_t *f = &c->free_q[cls][c->free_head[cls]];
        if (f->retire_serial <= completed_serial) {
            const int first = f->first;
            c->free_head[cls] = (c->free_head[cls] + 1) % CC_GEO_FREE_MAX;
            c->free_count[cls]--;
            return first;
        }
    }
    if (c->arena_used + c->class_verts[cls] <= c->arena_verts) {
        const int first = c->arena_used;
        c->arena_used += c->class_verts[cls];
        return first;
    }
    c->diag.alloc_fallbacks++;
    return -1;
}

cc_geo_entry_t *cc_geo_cache_slot(cc_geo_cache_t *c, uint64_t key,
                                  unsigned frame, uint64_t retire_serial)
{
    const unsigned idx = (unsigned)(key % CC_GEO_ENTRIES);
    cc_geo_entry_t *tomb = NULL, *lru = NULL;
    (void)frame;    /* the caller stamps last_frame when it fills the slot */
    for (unsigned i = 0; i < CC_GEO_PROBE; i++) {
        cc_geo_entry_t *e = &c->entries[(idx + i) % CC_GEO_ENTRIES];
        if (e->state == CC_GEO_NEVER_USED) {
            /* End of chain: the key is not live anywhere on it. */
            if (tomb) {
                c->diag.tombstones_live--;
                return tomb;
            }
            return e;
        }
        if (e->state == CC_GEO_TOMBSTONE) {
            if (!tomb)
                tomb = e;
            continue;
        }
        if (e->key == key) {
            /* Re-keyed in place: the old range retires, the slot is reused. */
            cc_geo_cache_release(c, e, retire_serial);
            c->diag.tombstones_live--;
            return e;
        }
        if (!lru || e->last_frame < lru->last_frame)
            lru = e;
    }
    if (tomb) {
        c->diag.tombstones_live--;
        return tomb;
    }
    /* Probe window full of live keys: the least recently used one yields. */
    c->diag.evictions++;
    cc_geo_cache_release(c, lru, retire_serial);
    c->diag.tombstones_live--;
    return lru;
}

void cc_geo_cache_gc(cc_geo_cache_t *c, unsigned frame, uint64_t retire_serial)
{
    if (frame % CC_GEO_GC_INTERVAL)
        return;
    for (int i = 0; i < CC_GEO_ENTRIES; i++) {
        cc_geo_entry_t *e = &c->entries[i];
        if (e->state == CC_GEO_LIVE && frame - e->last_frame > CC_GEO_GC_IDLE)
            cc_geo_cache_release(c, e, retire_serial);
    }
}

void cc_geo_cache_poll(cc_geo_cache_t *c, uint64_t submit_serial,
                       uint64_t completed_serial)
{
    unsigned pending = 0;
    uint64_t oldest = 0;
    for (int cls = 0; cls < CC_GEO_CLASSES; cls++) {
        for (int i = 0; i < c->free_count[cls]; i++) {
            const cc_geo_free_t *f =
                &c->free_q[cls][(c->free_head[cls] + i) % CC_GEO_FREE_MAX];
            if (f->retire_serial > completed_serial) {
                pending++;
                if (submit_serial >= f->retire_serial
                    && submit_serial - f->retire_serial > oldest)
                    oldest = submit_serial - f->retire_serial;
            }
        }
    }
    c->diag.pending_retire = pending;
    c->diag.oldest_retire_age = oldest;
}
