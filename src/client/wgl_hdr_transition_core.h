/*
 * WglHdrTransition pure state machine.
 *
 * This is the deep module's engine-free implementation.  The client wrapper
 * supplies Win32/WGL observations through this small interface; policy,
 * legal ordering, deadlines, intent lifetime, ownership and rollback remain
 * here.  Tests compile this exact file without the engine.
 */
#ifndef Q2PROX_WGL_HDR_TRANSITION_CORE_H
#define Q2PROX_WGL_HDR_TRANSITION_CORE_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    WHT_STABLE_SDR = 0,
    WHT_ENABLE_REQUESTED,
    WHT_OLD_PRESENT_QUIESCED,
    WHT_OUTPUT_ENABLE_PENDING,
    WHT_OUTPUT_SETTLE_WAIT,
    WHT_FP16_RECREATE_PENDING,
    WHT_FIRST_PRESENT_VERIFY,
    WHT_STABLE_HDR,
    WHT_DISABLE_REQUESTED,
    WHT_SDR_RECREATE_PENDING,
    WHT_OUTPUT_DISABLE_PENDING,
    WHT_OUTPUT_DISABLE_WAIT,
    WHT_ROLLBACK_PENDING,
    WHT_FAILED_STABLE_SDR
} wht_stage_t;

typedef enum {
    WHT_ERROR_NONE = 0,
    WHT_ERROR_NOT_ACTIVE,
    WHT_ERROR_NO_TARGET,
    WHT_ERROR_OUTPUT_REQUEST,
    WHT_ERROR_OUTPUT_TIMEOUT,
    WHT_ERROR_RECREATE,
    WHT_ERROR_WRONG_SURFACE,
    WHT_ERROR_DIMENSIONS,
    WHT_ERROR_FIRST_PRESENT,
    WHT_ERROR_CONTENT,
    WHT_ERROR_ILLEGAL_STAGE
} wht_error_t;

typedef struct {
    uint64_t transaction_id;
    uint64_t generation;
    wht_stage_t stage;
    wht_error_t error;
    bool desired_hdr;
    bool actual_hdr;
    bool active_world;
    bool target_valid;
    bool output_before;
    bool output_confirmed;
    bool output_owned_by_game;
    bool rollback;
    bool sentinel_verified;
    bool present_content_ok;
    uint32_t deadline_ms;
    uint32_t requested_width;
    uint32_t requested_height;
    uint32_t actual_width;
    uint32_t actual_height;
    uint32_t content_checksum;
    uint32_t sentinel_checksum;
    uint32_t content_coverage_ppm;
    uint32_t pre_present_rejections;
    uint32_t requested_transitions;
    uint32_t renderer_recreates;
    uint32_t setup_attempts;
} wht_transition_t;

void wht_reset(wht_transition_t *transition, bool actual_hdr);

/* Starts one transaction. Returns false without starting when the request is
 * already satisfied or cannot legally enter HDR from the supplied state. */
bool wht_request(wht_transition_t *transition, uint64_t transaction_id,
                 bool desired_hdr, bool active_world, bool target_valid,
                 bool output_enabled, uint32_t width, uint32_t height,
                 uint32_t now_ms, uint32_t settle_timeout_ms);

bool wht_old_surface_retired(wht_transition_t *transition, uint32_t now_ms,
                             uint32_t settle_timeout_ms);
bool wht_output_request_result(wht_transition_t *transition, bool accepted,
                               uint32_t now_ms, uint32_t settle_timeout_ms);
bool wht_output_sample(wht_transition_t *transition, bool enabled,
                       uint32_t now_ms);
bool wht_recreate_begin(wht_transition_t *transition);
bool wht_recreate_result(wht_transition_t *transition, bool initialized,
                         bool actual_hdr, uint32_t width, uint32_t height);
bool wht_sentinel_result(wht_transition_t *transition, bool gl_state_ok,
                         bool sentinel_ok, uint32_t checksum);
bool wht_first_present_result(wht_transition_t *transition, bool presented,
                              bool content_ok, bool dimensions_ok,
                              uint32_t checksum, uint32_t coverage_ppm);
bool wht_pre_present_sample(wht_transition_t *transition, bool content_ok,
                            bool dimensions_ok, uint32_t checksum,
                            uint32_t coverage_ppm, uint32_t max_rejections);
bool wht_begin_rollback(wht_transition_t *transition);
bool wht_abandon_failed_rollback(wht_transition_t *transition);

bool wht_in_progress(const wht_transition_t *transition);
bool wht_surface_wanted(const wht_transition_t *transition);
const char *wht_stage_name(wht_stage_t stage);
const char *wht_error_name(wht_error_t error);

#endif
