#include "wgl_hdr_transition_core.h"

#include <string.h>

static void fail_to_rollback(wht_transition_t *t, wht_error_t error)
{
    t->error = error;
    t->stage = WHT_ROLLBACK_PENDING;
    t->rollback = true;
}

static bool legal_output_wait_stage(wht_stage_t stage)
{
    return stage == WHT_OUTPUT_SETTLE_WAIT
        || stage == WHT_OUTPUT_DISABLE_WAIT;
}

void wht_reset(wht_transition_t *t, bool actual_hdr)
{
    uint32_t requested = t ? t->requested_transitions : 0;
    uint32_t recreates = t ? t->renderer_recreates : 0;
    uint32_t attempts = t ? t->setup_attempts : 0;
    if (!t)
        return;
    memset(t, 0, sizeof(*t));
    t->stage = actual_hdr ? WHT_STABLE_HDR : WHT_STABLE_SDR;
    t->actual_hdr = actual_hdr;
    t->desired_hdr = actual_hdr;
    t->requested_transitions = requested;
    t->renderer_recreates = recreates;
    t->setup_attempts = attempts;
}

bool wht_request(wht_transition_t *t, uint64_t transaction_id,
                 bool desired_hdr, bool active_world, bool target_valid,
                 bool output_enabled, uint32_t width, uint32_t height,
                 uint32_t now_ms, uint32_t settle_timeout_ms)
{
    if (!t || wht_in_progress(t) || desired_hdr == t->actual_hdr)
        return false;
    if (desired_hdr && !active_world) {
        t->error = WHT_ERROR_NOT_ACTIVE;
        return false;
    }
    if (!target_valid || !width || !height) {
        t->error = WHT_ERROR_NO_TARGET;
        return false;
    }

    t->transaction_id = transaction_id;
    t->generation++;
    t->desired_hdr = desired_hdr;
    t->active_world = active_world;
    t->target_valid = target_valid;
    t->output_before = output_enabled;
    t->output_confirmed = output_enabled;
    /* Preserve ownership across an HDR -> SDR transaction. */
    if (!desired_hdr && !t->actual_hdr)
        t->output_owned_by_game = false;
    t->rollback = false;
    t->sentinel_verified = false;
    t->present_content_ok = false;
    t->deadline_ms = now_ms + settle_timeout_ms;
    t->requested_width = width;
    t->requested_height = height;
    t->actual_width = 0;
    t->actual_height = 0;
    t->content_checksum = 0;
    t->sentinel_checksum = 0;
    t->content_coverage_ppm = 0;
    t->pre_present_rejections = 0;
    t->error = WHT_ERROR_NONE;
    t->stage = desired_hdr ? WHT_ENABLE_REQUESTED : WHT_DISABLE_REQUESTED;
    t->requested_transitions++;
    return true;
}

bool wht_old_surface_retired(wht_transition_t *t, uint32_t now_ms,
                             uint32_t settle_timeout_ms)
{
    if (!t || (t->stage != WHT_ENABLE_REQUESTED
               && t->stage != WHT_DISABLE_REQUESTED)) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->stage = WHT_OLD_PRESENT_QUIESCED;
    t->deadline_ms = now_ms + settle_timeout_ms;
    if (t->desired_hdr) {
        t->stage = t->output_confirmed
            ? WHT_FP16_RECREATE_PENDING : WHT_OUTPUT_ENABLE_PENDING;
    } else {
        t->stage = t->output_owned_by_game
            ? WHT_OUTPUT_DISABLE_PENDING : WHT_SDR_RECREATE_PENDING;
    }
    return true;
}

bool wht_output_request_result(wht_transition_t *t, bool accepted,
                               uint32_t now_ms, uint32_t settle_timeout_ms)
{
    if (!t || (t->stage != WHT_OUTPUT_ENABLE_PENDING
               && t->stage != WHT_OUTPUT_DISABLE_PENDING)) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    if (!accepted) {
        if (t->stage == WHT_OUTPUT_DISABLE_PENDING) {
            /* The readable SDR rollback wins over forcing a display setting.
             * Record the restore failure, but continue to the regular surface. */
            t->error = WHT_ERROR_OUTPUT_REQUEST;
            t->stage = WHT_SDR_RECREATE_PENDING;
        } else {
            fail_to_rollback(t, WHT_ERROR_OUTPUT_REQUEST);
        }
        return false;
    }
    t->deadline_ms = now_ms + settle_timeout_ms;
    t->stage = t->stage == WHT_OUTPUT_ENABLE_PENDING
        ? WHT_OUTPUT_SETTLE_WAIT : WHT_OUTPUT_DISABLE_WAIT;
    return true;
}

bool wht_output_sample(wht_transition_t *t, bool enabled, uint32_t now_ms)
{
    if (!t || !legal_output_wait_stage(t->stage)) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }

    bool want_enabled = t->stage == WHT_OUTPUT_SETTLE_WAIT;
    if (enabled == want_enabled) {
        t->output_confirmed = enabled;
        if (want_enabled) {
            t->output_owned_by_game = !t->output_before;
            t->stage = WHT_FP16_RECREATE_PENDING;
        } else {
            t->output_owned_by_game = false;
            t->stage = WHT_SDR_RECREATE_PENDING;
        }
        return true;
    }

    if ((int32_t)(now_ms - t->deadline_ms) >= 0) {
        if (want_enabled) {
            fail_to_rollback(t, WHT_ERROR_OUTPUT_TIMEOUT);
        } else {
            t->error = WHT_ERROR_OUTPUT_TIMEOUT;
            t->stage = WHT_SDR_RECREATE_PENDING;
        }
        return false;
    }
    return true;
}

bool wht_recreate_begin(wht_transition_t *t)
{
    if (!t || (t->stage != WHT_FP16_RECREATE_PENDING
               && t->stage != WHT_SDR_RECREATE_PENDING)) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->renderer_recreates++;
    t->setup_attempts++;
    return true;
}

bool wht_recreate_result(wht_transition_t *t, bool initialized,
                         bool actual_hdr, uint32_t width, uint32_t height)
{
    if (!t || (t->stage != WHT_FP16_RECREATE_PENDING
               && t->stage != WHT_SDR_RECREATE_PENDING)) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->actual_hdr = actual_hdr;
    t->actual_width = width;
    t->actual_height = height;
    if (!initialized) {
        fail_to_rollback(t, WHT_ERROR_RECREATE);
        return false;
    }
    if (actual_hdr != t->desired_hdr) {
        fail_to_rollback(t, WHT_ERROR_WRONG_SURFACE);
        return false;
    }
    if (width != t->requested_width || height != t->requested_height) {
        fail_to_rollback(t, WHT_ERROR_DIMENSIONS);
        return false;
    }
    t->stage = WHT_FIRST_PRESENT_VERIFY;
    return true;
}

bool wht_sentinel_result(wht_transition_t *t, bool gl_state_ok,
                         bool sentinel_ok, uint32_t checksum)
{
    if (!t || t->stage != WHT_FIRST_PRESENT_VERIFY) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->sentinel_checksum = checksum;
    if (!gl_state_ok) {
        fail_to_rollback(t, WHT_ERROR_DIMENSIONS);
        return false;
    }
    if (!sentinel_ok) {
        fail_to_rollback(t, WHT_ERROR_CONTENT);
        return false;
    }
    t->sentinel_verified = true;
    return true;
}

bool wht_first_present_result(wht_transition_t *t, bool presented,
                              bool content_ok, bool dimensions_ok,
                              uint32_t checksum, uint32_t coverage_ppm)
{
    if (!t || t->stage != WHT_FIRST_PRESENT_VERIFY) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->content_checksum = checksum;
    t->content_coverage_ppm = coverage_ppm;
    t->present_content_ok = content_ok;
    if (!presented) {
        fail_to_rollback(t, WHT_ERROR_FIRST_PRESENT);
        return false;
    }
    if (!dimensions_ok) {
        fail_to_rollback(t, WHT_ERROR_DIMENSIONS);
        return false;
    }
    if (!content_ok) {
        fail_to_rollback(t, WHT_ERROR_CONTENT);
        return false;
    }

    if (t->desired_hdr) {
        t->stage = WHT_STABLE_HDR;
        t->actual_hdr = true;
    } else {
        t->stage = t->rollback ? WHT_FAILED_STABLE_SDR : WHT_STABLE_SDR;
        t->actual_hdr = false;
    }
    return true;
}

bool wht_pre_present_sample(wht_transition_t *t, bool content_ok,
                            bool dimensions_ok, uint32_t checksum,
                            uint32_t coverage_ppm, uint32_t max_rejections)
{
    if (!t || t->stage != WHT_FIRST_PRESENT_VERIFY || !max_rejections) {
        if (t)
            fail_to_rollback(t, WHT_ERROR_ILLEGAL_STAGE);
        return false;
    }
    t->content_checksum = checksum;
    t->content_coverage_ppm = coverage_ppm;
    if (content_ok && dimensions_ok)
        return true;

    t->pre_present_rejections++;
    if (t->pre_present_rejections < max_rejections)
        return false;
    fail_to_rollback(t, dimensions_ok ? WHT_ERROR_CONTENT
                                      : WHT_ERROR_DIMENSIONS);
    return false;
}

bool wht_begin_rollback(wht_transition_t *t)
{
    if (!t || t->stage != WHT_ROLLBACK_PENDING)
        return false;
    t->rollback = true;
    t->desired_hdr = false;
    /* The rollback surface gets its own bounded first-present budget. */
    t->pre_present_rejections = 0;
    t->sentinel_verified = false;
    /* If this transaction enabled Advanced Color, the failed FP16 surface
     * must be retired before that game-owned display change is restored.
     * The wrapper calls this only after the current renderer is quiesced (or
     * immediately before a restart whose retirement hook processes this
     * stage), so the same ordering is used for normal disable and rollback. */
    t->stage = t->output_owned_by_game
        ? WHT_OUTPUT_DISABLE_PENDING : WHT_SDR_RECREATE_PENDING;
    return true;
}

bool wht_abandon_failed_rollback(wht_transition_t *t)
{
    if (!t || t->stage != WHT_ROLLBACK_PENDING || !t->rollback
        || t->actual_hdr) {
        return false;
    }
    t->desired_hdr = false;
    t->stage = WHT_FAILED_STABLE_SDR;
    return true;
}

bool wht_in_progress(const wht_transition_t *t)
{
    if (!t)
        return false;
    return t->stage != WHT_STABLE_SDR
        && t->stage != WHT_STABLE_HDR
        && t->stage != WHT_FAILED_STABLE_SDR;
}

bool wht_surface_wanted(const wht_transition_t *t)
{
    if (!t)
        return false;
    if (wht_in_progress(t))
        return t->desired_hdr && t->stage != WHT_ROLLBACK_PENDING;
    return t->stage == WHT_STABLE_HDR && t->actual_hdr;
}

const char *wht_stage_name(wht_stage_t stage)
{
    static const char *const names[] = {
        "stable_sdr", "enable_requested", "old_present_quiesced",
        "output_enable_pending", "output_settle_wait",
        "fp16_recreate_pending", "first_present_verify", "stable_hdr",
        "disable_requested", "sdr_recreate_pending",
        "output_disable_pending", "output_disable_wait",
        "rollback_pending", "failed_stable_sdr"
    };
    return (unsigned)stage < sizeof(names) / sizeof(names[0])
        ? names[stage] : "invalid";
}

const char *wht_error_name(wht_error_t error)
{
    static const char *const names[] = {
        "none", "not_active", "no_target", "output_request",
        "output_timeout", "recreate", "wrong_surface", "dimensions",
        "first_present", "content", "illegal_stage"
    };
    return (unsigned)error < sizeof(names) / sizeof(names[0])
        ? names[error] : "invalid";
}
