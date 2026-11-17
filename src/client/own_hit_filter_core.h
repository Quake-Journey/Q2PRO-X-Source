/*
 * own_hit_filter_core.h -- Q2PRO-X 1.5 local own-hit visual classifier.
 *
 * Engine-free by construction.  The client adapter supplies outer-message
 * boundaries, accepted player-frame evidence and temp-entity visuals.  The
 * same production state machine is compiled directly by the standalone test.
 */

#ifndef Q2PROX_OWN_HIT_FILTER_CORE_H
#define Q2PROX_OWN_HIT_FILTER_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define Q2PX_OWN_HIT_MAX_PENDING 32

typedef enum {
    Q2PX_OWN_HIT_BLOOD = 0,
    Q2PX_OWN_HIT_ARMOR_SPARK,
    Q2PX_OWN_HIT_ARMOR_BULLET_SPARK
} q2px_own_hit_visual_t;

enum {
    Q2PX_OWN_HIT_FRAME_ARMOR = 1u << 0
};

typedef struct {
    q2px_own_hit_visual_t visual;
    float pos[3];
    float dir[3];
} q2px_own_hit_event_t;

typedef void (*q2px_own_hit_emit_fn)(const q2px_own_hit_event_t *event,
                                     void *user);

typedef enum {
    Q2PX_OWN_HIT_DRAW_NOW = 0,
    Q2PX_OWN_HIT_DEFERRED = 1
} q2px_own_hit_submit_t;

typedef struct {
    bool have_health;
    int last_health;
    unsigned blood_time;
    float blood_origin[3];

    bool message_open;
    bool have_begin_origin;
    float begin_origin[3];
    bool have_latest_origin;
    float latest_origin[3];

    unsigned frame_evidence;
    bool have_armor_origin;
    float armor_origin[3];

    q2px_own_hit_event_t pending[Q2PX_OWN_HIT_MAX_PENDING];
    size_t pending_count;
} q2px_own_hit_filter_t;

void q2px_own_hit_filter_reset(q2px_own_hit_filter_t *filter);

/* Begins one top-level server message.  Any stale pending visuals are replayed
 * fail-visible before the new message state is opened. */
void q2px_own_hit_filter_begin(q2px_own_hit_filter_t *filter,
                               const float live_origin[3],
                               q2px_own_hit_emit_fn emit, void *user);

/* Supplies one accepted local player frame from the current outer message. */
void q2px_own_hit_filter_frame(q2px_own_hit_filter_t *filter,
                               bool active_and_valid, unsigned now,
                               int health, unsigned evidence,
                               const float snapshot_origin[3]);

/* Returns DEFERRED only when the caller must not draw the visual immediately. */
q2px_own_hit_submit_t q2px_own_hit_filter_submit(
    q2px_own_hit_filter_t *filter, bool hide_own,
    q2px_own_hit_visual_t visual,
    const float pos[3], const float dir[3]);

/* Resolves all visuals after the complete outer message, including any nested
 * compressed payload, has been parsed. */
void q2px_own_hit_filter_end(q2px_own_hit_filter_t *filter,
                             bool hide_own, unsigned now,
                             const float live_origin[3],
                             q2px_own_hit_emit_fn emit, void *user);

size_t q2px_own_hit_filter_pending(const q2px_own_hit_filter_t *filter);

/* Read-only export of the SAME own-blood classification the end-of-message
 * suppression already uses.  Added for Q2PRO-X 1.6 Player Contact Effects so
 * that layer can honour the accepted verdict instead of inventing a second
 * own-blood heuristic; it changes no behaviour of this filter and is
 * independent of `hide_own`.  Only meaningful after the complete outer message
 * has supplied its health / origin evidence. */
bool q2px_own_hit_filter_classify_own_blood(const q2px_own_hit_filter_t *filter,
                                            unsigned now,
                                            const float live_origin[3],
                                            const float pos[3]);

#endif /* Q2PROX_OWN_HIT_FILTER_CORE_H */
