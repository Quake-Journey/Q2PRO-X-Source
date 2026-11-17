/*
 * WglHdrTransition engine wrapper.
 *
 * The pure core owns policy and legal ordering.  This file is the one deep
 * module at the client/video/platform seam: callers submit desired state or a
 * frame tick; the implementation captures one target, retires the old
 * renderer, settles Windows Advanced Color, performs one bounded recreate,
 * verifies the first present and rolls back on any failed proof.
 */

#include "client.h"
#include "wgl_hdr_transition_core.h"

#ifdef _WIN32
#include "../windows/client.h"

#define WHT_SETTLE_TIMEOUT_MS 5000u
#define WHT_MAX_PRE_PRESENT_REJECTIONS 8u

typedef struct {
    bool initialized;
    bool map_session;
    bool cvar_pending;
    bool cvar_desired;
    char cvar_source[24];
    char cvar_old[16];
    char cvar_new[16];
    bool restart_owned;
    uint64_t next_transaction_id;
    wht_transition_t core;
    vid_hdr_output_info_t target;
    vid_hdr_output_info_t process_baseline;
    bool process_baseline_valid;
    vid_hdr_output_info_t owned_target;
    bool owned_target_valid;
    char target_selection[32];
    int requested_x;
    int requested_y;
    uintptr_t hwnd_before;
    uintptr_t hdc_before;
    uintptr_t hwnd_after;
    uintptr_t hdc_after;
    uint64_t window_generation;
    uint64_t context_generation;
    win_hdr_event_counts_t events_before;
    win_hdr_event_counts_t events_after;
    unsigned long last_native_error;
    cvar_t *fault;
    int transaction_fault;
} wht_runtime_t;

static wht_runtime_t wht;

static const char *source_name(from_t from)
{
    switch (from) {
    case FROM_STUFFTEXT: return "stufftext";
    case FROM_RCON: return "rcon";
    case FROM_MENU: return "menu";
    case FROM_CONSOLE: return Cmd_FromConfig() ? "config" : "console";
    case FROM_CMDLINE: return "command_line";
    case FROM_CODE: return "code";
    default: return "unknown";
    }
}

static bool native_wgl(void)
{
    return vid && vid->name && !Q_stricmp(vid->name, "win32wgl");
}

static bool desired_hdr_now(void)
{
    return Cvar_VariableInteger("gl_hdr") > 0
        && Cvar_VariableInteger("gl_hdr_output") > 0;
}

static int fault_mode(void)
{
    return wht.fault ? wht.fault->integer : 0;
}

static bool transaction_fault_is(int mode)
{
    return wht.transaction_fault == mode;
}

static void trace_stage(const char *event)
{
    Com_Printf("WglHdrTransition: tx=%llu gen=%llu event=%s stage=%s "
               "desired=%s actual=%s error=%s deadline=%u\n",
               (unsigned long long)wht.core.transaction_id,
               (unsigned long long)wht.core.generation,
               event, wht_stage_name(wht.core.stage),
               wht.core.desired_hdr ? "fp16" : "regular",
               wht.core.actual_hdr ? "fp16" : "regular",
               wht_error_name(wht.core.error), wht.core.deadline_ms);
}

static bool capture_request(bool desired, bool surface_allowed)
{
    win_pending_output_info_t pending;
    memset(&pending, 0, sizeof(pending));
    win_get_pending_output_info(&pending);

    if (!desired && wht.core.output_owned_by_game && wht.owned_target_valid) {
        wht.target = wht.owned_target;
        Q_strlcpy(wht.target_selection, "game-owned-target",
                  sizeof(wht.target_selection));
    } else {
        wht.target = pending.output;
        Q_strlcpy(wht.target_selection, pending.selection,
                  sizeof(wht.target_selection));
    }

    bool target_valid = wht.target.status == VID_HDR_PROBE_OK
        && wht.target.displayconfig_identity_valid;
    bool output_enabled = wht.target.windows_hdr_enabled
        || (wht.target.advanced_color_valid
            && wht.target.advanced_color_enabled);
    bool baseline_match = wht.process_baseline_valid
        && wht.process_baseline.displayconfig_adapter_high
            == wht.target.displayconfig_adapter_high
        && wht.process_baseline.displayconfig_adapter_low
            == wht.target.displayconfig_adapter_low
        && wht.process_baseline.displayconfig_target_id
            == wht.target.displayconfig_target_id;
    if (baseline_match && (wht.process_baseline.windows_hdr_enabled
        || (wht.process_baseline.advanced_color_valid
            && wht.process_baseline.advanced_color_enabled))) {
        output_enabled = true;
    }
    wht.requested_x = win.rc.x;
    wht.requested_y = win.rc.y;
    wht.hwnd_before = (uintptr_t)win.wnd;
    wht.hdc_before = (uintptr_t)win.dc;
    win_hdr_get_event_counts(&wht.events_before);

    if (!wht_request(&wht.core, ++wht.next_transaction_id, desired,
                     surface_allowed, target_valid, output_enabled,
                     (uint32_t)r_config.width, (uint32_t)r_config.height,
                     Sys_Milliseconds(), WHT_SETTLE_TIMEOUT_MS)) {
        trace_stage("request_rejected");
        return false;
    }

    /* Fault injection is session-only and one-shot. Keep it attached to this
     * transaction so an internal retry cannot lose it, then clear the cvar so
     * a successful SDR rollback is never poisoned by the same injected fault. */
    wht.transaction_fault = fault_mode();
    if (wht.transaction_fault)
        Cvar_SetByVar(wht.fault, "0", FROM_CODE);

    Com_Printf("WglHdrTransition: tx=%llu request source=%s cvar=%s->%s fault=%d "
               "logical=%s target=%s adapter=%ld:%lu source=%lu target_id=%lu "
               "advanced_color_before=%d observed_ac=%d process_ac=%d "
               "geometry=%dx%d%+d%+d selection=%s\n",
               (unsigned long long)wht.core.transaction_id,
               wht.cvar_source, wht.cvar_old, wht.cvar_new,
               wht.transaction_fault,
               surface_allowed ? "map-session" : "no-map",
               wht.target.device_name,
               (long)wht.target.displayconfig_adapter_high,
               (unsigned long)wht.target.displayconfig_adapter_low,
               (unsigned long)wht.target.displayconfig_source_id,
               (unsigned long)wht.target.displayconfig_target_id,
               output_enabled ? 1 : 0,
               wht.target.advanced_color_enabled ? 1 : 0,
               baseline_match
                   && wht.process_baseline.advanced_color_enabled ? 1 : 0,
               r_config.width, r_config.height, win.rc.x, win.rc.y,
               wht.target_selection);
    return true;
}

static void process_output_stage(void)
{
    if (wht.core.stage != WHT_OUTPUT_ENABLE_PENDING
        && wht.core.stage != WHT_OUTPUT_DISABLE_PENDING)
        return;

    bool enable = wht.core.stage == WHT_OUTPUT_ENABLE_PENDING;
    unsigned long native_error = 0;
    bool accepted = win_hdr_request_captured_target(&wht.target, enable,
                                                    &native_error);
    wht.last_native_error = native_error;
    wht_output_request_result(&wht.core, accepted, Sys_Milliseconds(),
                              WHT_SETTLE_TIMEOUT_MS);
    Com_Printf("WglHdrTransition: tx=%llu Advanced Color request=%d "
               "accepted=%d native=%#lx\n",
               (unsigned long long)wht.core.transaction_id,
               enable ? 1 : 0, accepted ? 1 : 0, native_error);

    while (wht.core.stage == WHT_OUTPUT_SETTLE_WAIT
           || wht.core.stage == WHT_OUTPUT_DISABLE_WAIT) {
        bool observed = false;
        bool query_ok = win_hdr_query_captured_target(&wht.target, &observed);
        if (transaction_fault_is(1))
            observed = !enable;
        if (!query_ok && !transaction_fault_is(1)) {
            wht_output_sample(&wht.core, !enable, wht.core.deadline_ms);
            break;
        }
        wht_output_sample(&wht.core, observed, Sys_Milliseconds());
        if (wht.core.stage != WHT_OUTPUT_SETTLE_WAIT
            && wht.core.stage != WHT_OUTPUT_DISABLE_WAIT) {
            Com_Printf("WglHdrTransition: tx=%llu Advanced Color confirmed=%d\n",
                       (unsigned long long)wht.core.transaction_id,
                       observed ? 1 : 0);
            break;
        }
        win_hdr_pump_transition_events();
        Sys_Sleep(10);
    }

    if (enable && wht.core.output_owned_by_game) {
        wht.owned_target = wht.target;
        wht.owned_target_valid = true;
    } else if (!enable && !wht.core.output_owned_by_game) {
        wht.owned_target_valid = false;
    }
    trace_stage("output_settle_done");
}

static void prepare_recreate(void)
{
    process_output_stage();
    if (wht.core.stage == WHT_ROLLBACK_PENDING) {
        wht_begin_rollback(&wht.core);
        trace_stage("rollback_begin");
    }
    if (wht.core.stage == WHT_FP16_RECREATE_PENDING
        || wht.core.stage == WHT_SDR_RECREATE_PENDING) {
        wht_recreate_begin(&wht.core);
        trace_stage("recreate_begin");
    }
}

static void run_owned_restart(void)
{
    wht.restart_owned = true;
    CL_RestartRefresh(true);
    wht.restart_owned = false;

    /* A wrong surface or dimension is known before it can be presented.
     * Roll back immediately inside the same transaction. */
    if (wht.core.stage == WHT_ROLLBACK_PENDING) {
        wht_begin_rollback(&wht.core);
        trace_stage("rollback_begin");
        wht.restart_owned = true;
        CL_RestartRefresh(true);
        wht.restart_owned = false;
    }
}

void CL_WglHdrTransition_Init(void)
{
    memset(&wht, 0, sizeof(wht));
    wht.initialized = true;
    wht.next_transaction_id = 0;
    wht_reset(&wht.core, IMG_TrueHDRActive());
    wht.fault = Cvar_Get("vid_hdr_transition_fault", "0", 0);
    Cmd_AddCommand("gl_hdr_transition_info", CL_WglHdrTransition_PrintInfo);
}

void CL_WglHdrTransition_Shutdown(void)
{
    if (!wht.initialized)
        return;
    if (wht.core.output_owned_by_game && wht.owned_target_valid) {
        unsigned long native_error = 0;
        bool accepted = win_hdr_request_captured_target(
            &wht.owned_target, false, &native_error);
        bool confirmed = false;
        uint32_t deadline = Sys_Milliseconds() + WHT_SETTLE_TIMEOUT_MS;
        while (accepted) {
            bool enabled = true;
            if (win_hdr_query_captured_target(&wht.owned_target, &enabled)
                && !enabled) {
                confirmed = true;
                break;
            }
            if ((int32_t)(Sys_Milliseconds() - deadline) >= 0)
                break;
            win_hdr_pump_transition_events();
            Sys_Sleep(10);
        }
        Com_Printf("WglHdrTransition: shutdown restore Advanced Color "
                   "accepted=%d confirmed=%d native=%#lx\n",
                   accepted ? 1 : 0, confirmed ? 1 : 0, native_error);
    }
    Cmd_RemoveCommand("gl_hdr_transition_info");
    memset(&wht, 0, sizeof(wht));
}

void CL_WglHdrTransition_CaptureOutputBaseline(void)
{
    if (!wht.initialized || wht.restart_owned || wht.process_baseline_valid)
        return;
    win_pending_output_info_t pending;
    memset(&pending, 0, sizeof(pending));
    win_get_pending_output_info(&pending);
    if (pending.output.status != VID_HDR_PROBE_OK
        || !pending.output.displayconfig_identity_valid) {
        return;
    }
    wht.process_baseline = pending.output;
    wht.process_baseline_valid = true;
    Com_Printf("WglHdrTransition: process baseline target=%s "
               "adapter=%ld:%lu target_id=%lu windows_hdr=%d "
               "advanced_color=%d selection=%s\n",
               pending.output.device_name,
               (long)pending.output.displayconfig_adapter_high,
               (unsigned long)pending.output.displayconfig_adapter_low,
               (unsigned long)pending.output.displayconfig_target_id,
               pending.output.windows_hdr_enabled ? 1 : 0,
               pending.output.advanced_color_enabled ? 1 : 0,
               pending.selection);
}

void CL_WglHdrTransition_OnCvarChange(const char *name,
                                      const char *old_value,
                                      const char *new_value, from_t from)
{
    if (!wht.initialized || Q_stricmp(name, "gl_hdr_output"))
        return;
    wht.cvar_pending = true;
    wht.cvar_desired = Q_atoi(new_value) > 0;
    Q_strlcpy(wht.cvar_source, source_name(from), sizeof(wht.cvar_source));
    Q_strlcpy(wht.cvar_old, old_value, sizeof(wht.cvar_old));
    Q_strlcpy(wht.cvar_new, new_value, sizeof(wht.cvar_new));
}

bool CL_WglHdrTransition_RunFrame(void)
{
    if (!wht.initialized || !cls.ref_initialized || !native_wgl())
        return false;

    /* ca_connected and ca_loading are normal states inside one map session.
     * Tying FP16 lifetime to ca_active disabled HDR on every changelevel and
     * re-enabled it only after the next map had already warmed its SDR shader
     * set.  The explicit session lifetime is stable across that state churn. */
    bool desired = desired_hdr_now() && wht.map_session;
    bool lifecycle_mismatch = desired != wht.core.actual_hdr;
    bool explicit_request = wht.cvar_pending;

    if (wht.core.stage == WHT_ROLLBACK_PENDING) {
        if (wht.core.rollback && wht_abandon_failed_rollback(&wht.core)) {
            trace_stage("rollback_failed_terminal");
            return false;
        }
        run_owned_restart();
        return true;
    }

    if (wht_in_progress(&wht.core))
        return false;
    /* A proved fallback is terminal until the user makes a new explicit
     * request. Re-evaluating the unchanged requested cvar every frame would
     * turn a missing FP16 format into an unbounded restart loop. */
    if (wht.core.stage == WHT_FAILED_STABLE_SDR && !explicit_request)
        return false;
    if (!explicit_request && !lifecycle_mismatch)
        return false;

    /* Controlled RED: allow the generic owner to consume the cvar refresh
     * once. The retained request then drives the second transaction. */
    if (explicit_request && fault_mode() == 7) {
        Com_Printf("WglHdrTransition: CONTROLLED_RED fault=7 "
                   "legacy_generic_first_restart\n");
        Cvar_SetByVar(wht.fault, "0", FROM_CODE);
        return false;
    }

    if (!explicit_request) {
        Q_strlcpy(wht.cvar_source, "lifecycle", sizeof(wht.cvar_source));
        Q_strlcpy(wht.cvar_old, wht.core.actual_hdr ? "1" : "0",
                  sizeof(wht.cvar_old));
        Q_strlcpy(wht.cvar_new, desired ? "1" : "0", sizeof(wht.cvar_new));
    }
    if (!capture_request(explicit_request ? wht.cvar_desired : desired,
                         wht.map_session)) {
        wht.cvar_pending = false;
        return false;
    }
    wht.cvar_pending = false;
    run_owned_restart();
    return true;
}

bool CL_WglHdrTransition_MapLoadBegin(void)
{
    if (!wht.initialized)
        return false;

    wht.map_session = true;

    /* This hook runs while the client is still ca_connected, before
     * CL_Precache_f enters ca_loading.  Therefore the owned restart creates
     * the final FP16 renderer without trying to reload or prewarm a map; the
     * normal precache path that follows warms that renderer exactly once. */
    if (!cls.ref_initialized || !native_wgl() || !desired_hdr_now()
        || wht.core.actual_hdr || wht_in_progress(&wht.core)) {
        return false;
    }
    if (wht.core.stage == WHT_FAILED_STABLE_SDR)
        return false;

    Q_strlcpy(wht.cvar_source, "map_load", sizeof(wht.cvar_source));
    Q_strlcpy(wht.cvar_old, wht.core.actual_hdr ? "1" : "0",
              sizeof(wht.cvar_old));
    Q_strlcpy(wht.cvar_new, "1", sizeof(wht.cvar_new));
    if (!capture_request(true, true))
        return false;

    wht.cvar_pending = false;
    run_owned_restart();
    return true;
}

void CL_WglHdrTransition_MapSessionEnd(void)
{
    if (wht.initialized)
        wht.map_session = false;
}

bool CL_WglHdrTransition_SurfaceWantedNow(void)
{
    if (!wht.initialized)
        return cls.state == ca_active;
    if (transaction_fault_is(3)
        && wht.core.stage == WHT_FP16_RECREATE_PENDING)
        return false;
    return wht_surface_wanted(&wht.core);
}

void CL_WglHdrTransition_RendererRetired(void)
{
    if (!wht.initialized || !wht.restart_owned)
        return;
    if (wht.core.stage == WHT_ENABLE_REQUESTED
        || wht.core.stage == WHT_DISABLE_REQUESTED) {
        wht_old_surface_retired(&wht.core, Sys_Milliseconds(),
                                WHT_SETTLE_TIMEOUT_MS);
        trace_stage("old_renderer_retired");
    }
    prepare_recreate();
}

void CL_WglHdrTransition_RendererRecreated(void)
{
    bool actual_hdr = IMG_TrueHDRActive();
    if (!wht.initialized)
        return;
    if (!wht.restart_owned) {
        /* EGL owns its ordinary CVAR_REFRESH. Do not carry an already handled
         * EGL gl_hdr_output change into a later WGL backend switch. */
        if (!native_wgl())
            wht.cvar_pending = false;
        if (!wht_in_progress(&wht.core)) {
            wht.core.actual_hdr = actual_hdr;
            wht.core.desired_hdr = actual_hdr;
            wht.core.stage = actual_hdr ? WHT_STABLE_HDR : WHT_STABLE_SDR;
        }
        return;
    }

    int width = r_config.width;
    int height = r_config.height;
    if (transaction_fault_is(4) && !wht.core.rollback)
        width += 4;
    wht_recreate_result(&wht.core, cls.ref_initialized, actual_hdr,
                        (uint32_t)width, (uint32_t)height);
    wht.hwnd_after = (uintptr_t)win.wnd;
    wht.hdc_after = (uintptr_t)win.dc;
    wht.window_generation++;
    wht.context_generation++;
    win_hdr_get_event_counts(&wht.events_after);
    Com_Printf("WglHdrTransition: tx=%llu recreated actual=%s "
               "geometry=%dx%d hwnd=%p->%p hdc=%p->%p events=%llu/%llu/%llu/%llu\n",
               (unsigned long long)wht.core.transaction_id,
               actual_hdr ? "fp16" : "regular", r_config.width, r_config.height,
               (void *)wht.hwnd_before, (void *)wht.hwnd_after,
               (void *)wht.hdc_before, (void *)wht.hdc_after,
               (unsigned long long)(wht.events_after.display_change
                                    - wht.events_before.display_change),
               (unsigned long long)(wht.events_after.dpi_change
                                    - wht.events_before.dpi_change),
               (unsigned long long)(wht.events_after.size
                                    - wht.events_before.size),
               (unsigned long long)(wht.events_after.window_pos_change
                                    - wht.events_before.window_pos_change));
    trace_stage("renderer_recreated");
}

bool CL_WglHdrTransition_ForceFp16Failure(void)
{
    return wht.initialized && transaction_fault_is(2)
        && wht.core.stage == WHT_FP16_RECREATE_PENDING;
}

bool CL_WglHdrTransition_NeedsFirstPresentProof(void)
{
    return wht.initialized && wht.core.stage == WHT_FIRST_PRESENT_VERIFY;
}

bool CL_WglHdrTransition_NeedsSentinelProof(void)
{
    return CL_WglHdrTransition_NeedsFirstPresentProof()
        && !wht.core.sentinel_verified;
}

void CL_WglHdrTransition_OnSentinelProof(bool gl_state_ok, bool sentinel_ok,
                                         uint32_t checksum)
{
    if (!CL_WglHdrTransition_NeedsSentinelProof())
        return;
    wht_sentinel_result(&wht.core, gl_state_ok, sentinel_ok, checksum);
    Com_Printf("WglHdrTransition: tx=%llu sentinel gl_state=%d content=%d "
               "checksum=%08x\n",
               (unsigned long long)wht.core.transaction_id,
               gl_state_ok ? 1 : 0, sentinel_ok ? 1 : 0, checksum);
    trace_stage("sentinel_done");
}

bool CL_WglHdrTransition_ApproveFirstPresent(bool gl_state_ok, bool content_ok,
                                             uint32_t checksum,
                                             uint32_t coverage_ppm,
                                             int width, int height)
{
    if (!CL_WglHdrTransition_NeedsFirstPresentProof())
        return true;
    if (transaction_fault_is(5) && !wht.core.rollback) {
        content_ok = false;
        checksum = 0;
        coverage_ppm = 0;
    } else if (transaction_fault_is(6) && !wht.core.rollback) {
        content_ok = false;
        checksum = 0x50505050u;
        coverage_ppm = 500000u;
    }
    bool dimensions_ok = width == (int)wht.core.requested_width
        && height == (int)wht.core.requested_height && gl_state_ok;
    uint32_t max_rejections = wht.core.desired_hdr
        ? 1u : WHT_MAX_PRE_PRESENT_REJECTIONS;
    bool approved = wht_pre_present_sample(
        &wht.core, content_ok, dimensions_ok, checksum, coverage_ppm,
        max_rejections);
    if (!approved) {
        Com_Printf("WglHdrTransition: tx=%llu pre_present_rejected=%u/%u "
                   "gl_state=%d content=%d checksum=%08x coverage_ppm=%u "
                   "size=%dx%d\n",
                   (unsigned long long)wht.core.transaction_id,
                   wht.core.pre_present_rejections,
                   max_rejections,
                   gl_state_ok ? 1 : 0, content_ok ? 1 : 0,
                   checksum, coverage_ppm, width, height);
        trace_stage("pre_present_suppressed");
    }
    return approved;
}

void CL_WglHdrTransition_OnFirstPresent(bool presented,
                                        unsigned long native_error,
                                        bool gl_state_ok, bool content_ok,
                                        uint32_t checksum,
                                        uint32_t coverage_ppm,
                                        int width, int height)
{
    if (!CL_WglHdrTransition_NeedsFirstPresentProof())
        return;
    bool dimensions_ok = width == (int)wht.core.requested_width
        && height == (int)wht.core.requested_height && gl_state_ok;
    wht.last_native_error = native_error;
    wht_first_present_result(&wht.core, presented, content_ok,
                             dimensions_ok, checksum, coverage_ppm);
    Com_Printf("WglHdrTransition: tx=%llu first_present=%d native=%#lx "
               "gl_state=%d content=%d checksum=%08x coverage_ppm=%u size=%dx%d\n",
               (unsigned long long)wht.core.transaction_id,
               presented ? 1 : 0, native_error, gl_state_ok ? 1 : 0,
               content_ok ? 1 : 0, checksum, coverage_ppm, width, height);
    trace_stage("first_present_done");
}

void CL_WglHdrTransition_PrintInfo(void)
{
    Com_Printf("\n------ WGL HDR Transition ------\n");
    Com_Printf("Transaction:             id=%llu generation=%llu stage=%s deadline=%u\n",
               (unsigned long long)wht.core.transaction_id,
               (unsigned long long)wht.core.generation,
               wht_stage_name(wht.core.stage), wht.core.deadline_ms);
    Com_Printf("Requested / actual:      %s / %s (map_session=%s request_allowed=%s)\n",
               wht.core.desired_hdr ? "FP16" : "regular",
               wht.core.actual_hdr ? "FP16" : "regular",
               wht.map_session ? "held" : "no-map",
               wht.core.active_world ? "yes" : "no");
    Com_Printf("Output identity:         %s adapter=%ld:%lu source=%lu target=%lu\n",
               wht.target.device_name,
               (long)wht.target.displayconfig_adapter_high,
               (unsigned long)wht.target.displayconfig_adapter_low,
               (unsigned long)wht.target.displayconfig_source_id,
               (unsigned long)wht.target.displayconfig_target_id);
    Com_Printf("Windows HDR:             before=%d confirmed=%d owned_by_game=%d native=%#lx\n",
               wht.core.output_before ? 1 : 0,
               wht.core.output_confirmed ? 1 : 0,
               wht.core.output_owned_by_game ? 1 : 0,
               wht.last_native_error);
    Com_Printf("Geometry:                requested=%ux%u actual=%ux%u origin=%+d%+d\n",
               wht.core.requested_width, wht.core.requested_height,
               wht.core.actual_width, wht.core.actual_height,
               wht.requested_x, wht.requested_y);
    Com_Printf("Native generations:      window=%llu context/renderer=%llu hwnd=%p hdc=%p\n",
               (unsigned long long)wht.window_generation,
               (unsigned long long)wht.context_generation,
               (void *)wht.hwnd_after, (void *)wht.hdc_after);
    Com_Printf("Counts:                  requests=%u recreates=%u setup_attempts=%u pre_present_rejections=%u\n",
               wht.core.requested_transitions, wht.core.renderer_recreates,
               wht.core.setup_attempts, wht.core.pre_present_rejections);
    Com_Printf("First present:           sentinel=%s/%08x checksum=%08x coverage_ppm=%u content=%s\n",
               wht.core.sentinel_verified ? "verified" : "not_verified",
               wht.core.sentinel_checksum,
               wht.core.content_checksum, wht.core.content_coverage_ppm,
               wht.core.present_content_ok ? "verified" : "not_verified");
    Com_Printf("Last error / rollback:   %s / %s\n",
               wht_error_name(wht.core.error), wht.core.rollback ? "yes" : "no");
    Com_Printf("--------------------------------\n\n");
}

#else

void CL_WglHdrTransition_Init(void) {}
void CL_WglHdrTransition_Shutdown(void) {}
void CL_WglHdrTransition_CaptureOutputBaseline(void) {}
void CL_WglHdrTransition_OnCvarChange(const char *name, const char *old_value,
                                      const char *new_value, from_t from)
{
    (void)name; (void)old_value; (void)new_value; (void)from;
}
bool CL_WglHdrTransition_RunFrame(void) { return false; }
bool CL_WglHdrTransition_SurfaceWantedNow(void) { return false; }
bool CL_WglHdrTransition_MapLoadBegin(void) { return false; }
void CL_WglHdrTransition_MapSessionEnd(void) {}
void CL_WglHdrTransition_RendererRetired(void) {}
void CL_WglHdrTransition_RendererRecreated(void) {}
bool CL_WglHdrTransition_ForceFp16Failure(void) { return false; }
bool CL_WglHdrTransition_NeedsFirstPresentProof(void) { return false; }
bool CL_WglHdrTransition_NeedsSentinelProof(void) { return false; }
void CL_WglHdrTransition_OnSentinelProof(bool gl_state_ok, bool sentinel_ok,
                                         uint32_t checksum)
{
    (void)gl_state_ok; (void)sentinel_ok; (void)checksum;
}
bool CL_WglHdrTransition_ApproveFirstPresent(bool gl_state_ok, bool content_ok,
                                             uint32_t checksum,
                                             uint32_t coverage_ppm,
                                             int width, int height)
{
    (void)gl_state_ok; (void)content_ok; (void)checksum; (void)coverage_ppm;
    (void)width; (void)height;
    return true;
}
void CL_WglHdrTransition_OnFirstPresent(bool presented,
                                        unsigned long native_error,
                                        bool gl_state_ok, bool content_ok,
                                        uint32_t checksum,
                                        uint32_t coverage_ppm,
                                        int width, int height)
{
    (void)presented; (void)native_error; (void)gl_state_ok; (void)content_ok;
    (void)checksum; (void)coverage_ppm; (void)width; (void)height;
}
void CL_WglHdrTransition_PrintInfo(void) {}

#endif
