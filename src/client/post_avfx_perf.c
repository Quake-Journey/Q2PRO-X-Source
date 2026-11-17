/*
 * Q2PRO-X Post-AVFX Visual Performance Audit harness — P0 diagnostics.
 *
 * Per TZ tz_2026-05-14_post_avfx_visual_perf_audit_ru.md §"P0 — automatic
 * diagnostics first".  Implements:
 *
 *   post_avfx_perf_capture <scenario> <seconds> [condump_name] [next_command] [warmup_seconds]
 *     One-shot: latch scenario + target frame count + optional condump
 *     filename, sample per-frame time over the target window, then
 *     print the POST_AVFX_PERF_BEGIN/END block, invoke the existing
 *     diagnostic dump commands, and (if a condump name was given)
 *     write the resulting console buffer to disk.  Deactivates itself
 *     after firing.
 *
 *   post_avfx_perf_snapshot
 *     Print the POST_AVFX_PERF block on demand using whatever frame
 *     samples have accumulated since the last reset.  Useful for
 *     diagnosing in-progress runs without auto-disabling.
 *
 *   post_avfx_perf_reset
 *     Zero the frame-time sampler.  Implicit on every Capture call.
 *
 * The per-frame tick is hooked from CL_Frame after R_FRAMES++; when
 * inactive it is a single load+branch.  No file-level cost on
 * scenarios that never call Capture.
 *
 * Scope rule (TZ §"Жёсткие требования" 1): this file ONLY adds
 * diagnostics.  Zero optimization code, zero behaviour changes.  All
 * existing render / AVFX / vis-items paths untouched.
 */

#include "client.h"

#include "frame_capture.inc"

/* Public entry points — called from main.c (CL_Init and CL_Frame). */
void CL_PostAvfxPerf_Init(void);
void CL_PostAvfxPerf_Tick(void);

#define POST_AVFX_PERF_HISTO_CAP 8192   /* enough for ~40s @ 200 FPS or ~136s @ 60 FPS */
#define POST_AVFX_PERF_NAME_MAX  64
#define POST_AVFX_PERF_NEXT_MAX  256

/* Skip the first 500 ms of samples after Capture arms.  A scenario
 * cfg typically follows `map q2dm1; exec ...` which triggers a
 * worst-case load spike on the first rendered frame (model paging,
 * texture warmup, BSP cache fill).  Without the grace period, that
 * one frame dominates `ms_max` / p95 and gives PO a nonsense reading
 * (PO 2026-05-14 condump: `ms_max=339.181` on baseline scenario). */
#define POST_AVFX_PERF_GRACE_US  (500 * 1000)   /* 500 ms */

typedef struct {
    int       active;                   /* 1 if Capture is currently sampling */
    int       hygiene_reset_pending;     /* 1 = queue vis_perf_reset / cl_avfx_perf_reset at grace-end */
    uint64_t  target_us;                 /* duration in microseconds before auto-fire */
    uint64_t  warmup_us;                 /* excluded settling/growth time before sampling */
    uint64_t  start_us;                  /* Sys_Microseconds() at Capture arm (0 = not yet started) */
    uint64_t  grace_until_us;            /* skip sample writes until this timestamp */
    int       frames;                    /* frames sampled so far (post-grace) */
    int       histo_count;               /* min(frames, HISTO_CAP) */
    uint64_t  last_us;                   /* Sys_Microseconds() at previous tick (0 = first sample) */
    uint64_t  ms_sum_us;                 /* sum of per-frame deltas in us */
    uint64_t  ms_min_us;                 /* min per-frame delta in us (UINT64_MAX = none) */
    uint64_t  ms_max_us;                 /* max per-frame delta in us */
    uint32_t  histo_us[POST_AVFX_PERF_HISTO_CAP]; /* per-frame deltas for p95 sort */
    char      scenario[POST_AVFX_PERF_NAME_MAX];
    char      condump_name[POST_AVFX_PERF_NAME_MAX];
    char      next_command[POST_AVFX_PERF_NEXT_MAX];
} post_avfx_perf_state_t;

static post_avfx_perf_state_t s_paf;

typedef struct {
    bool active;
    uint64_t start_us, last_us, warmup_us, segment_us, switch_us;
    uint64_t sum_us[2];
    uint32_t frames[2];
    int phase;
    int segments_done;
    int segments_total;
    char condump_name[POST_AVFX_PERF_NAME_MAX];
} reflection_ab_state_t;

static reflection_ab_state_t s_reflect_ab;

static void post_reflection_ab_set_(int enabled)
{
    cvar_t *cv = Cvar_FindVar("cl_avfx_rain_puddle_model_reflection");
    if (cv)
        Cvar_SetInteger(cv, enabled, FROM_CODE);
}

static void post_reflection_ab_finish_(void)
{
    const double on_ms = s_reflect_ab.frames[1]
        ? (double)s_reflect_ab.sum_us[1] / s_reflect_ab.frames[1] * 0.001 : 0.0;
    const double off_ms = s_reflect_ab.frames[0]
        ? (double)s_reflect_ab.sum_us[0] / s_reflect_ab.frames[0] * 0.001 : 0.0;
    Com_Printf("POST_REFLECTION_AB_BEGIN\n");
    Com_Printf("ON  frames=%u ms_avg=%.3f fps_avg=%.1f\n",
        s_reflect_ab.frames[1], on_ms, on_ms > 0.0 ? 1000.0 / on_ms : 0.0);
    Com_Printf("OFF frames=%u ms_avg=%.3f fps_avg=%.1f\n",
        s_reflect_ab.frames[0], off_ms, off_ms > 0.0 ? 1000.0 / off_ms : 0.0);
    Com_Printf("COST ms=%.3f fps_delta=%.1f\n", on_ms - off_ms,
        (off_ms > 0.0 ? 1000.0 / off_ms : 0.0) -
        (on_ms > 0.0 ? 1000.0 / on_ms : 0.0));
    Com_Printf("POST_REFLECTION_AB_END\n");
    post_reflection_ab_set_(1);
    Cbuf_AddText(&cmd_buffer, "wait 3\ncl_avfx_info\n");
    if (s_reflect_ab.condump_name[0]) {
        char cmd[128];
        Q_snprintf(cmd, sizeof(cmd), "condump %s\n", s_reflect_ab.condump_name);
        Cbuf_AddText(&cmd_buffer, cmd);
    }
    Cbuf_AddText(&cmd_buffer, "quit\n");
    s_reflect_ab.active = false;
}

static void post_reflection_ab_tick_(uint64_t now_us)
{
    if (!s_reflect_ab.active)
        return;
    if (!s_reflect_ab.start_us) {
        s_reflect_ab.start_us = s_reflect_ab.last_us = now_us;
        s_reflect_ab.switch_us = now_us + s_reflect_ab.warmup_us;
        return;
    }
    const uint64_t delta = now_us - s_reflect_ab.last_us;
    s_reflect_ab.last_us = now_us;
    if (now_us < s_reflect_ab.start_us + s_reflect_ab.warmup_us)
        return;
    if (s_reflect_ab.switch_us == s_reflect_ab.start_us + s_reflect_ab.warmup_us) {
        s_reflect_ab.phase = 1;
        post_reflection_ab_set_(1);
        s_reflect_ab.switch_us = now_us + s_reflect_ab.segment_us;
        return;
    }
    if (delta > 0 && delta <= 2000000ULL) {
        s_reflect_ab.sum_us[s_reflect_ab.phase] += delta;
        s_reflect_ab.frames[s_reflect_ab.phase]++;
    }
    if (now_us < s_reflect_ab.switch_us)
        return;
    s_reflect_ab.segments_done++;
    if (s_reflect_ab.segments_done >= s_reflect_ab.segments_total) {
        post_reflection_ab_finish_();
        return;
    }
    s_reflect_ab.phase ^= 1;
    post_reflection_ab_set_(s_reflect_ab.phase);
    s_reflect_ab.switch_us = now_us + s_reflect_ab.segment_us;
}

static void CL_PostReflectionAb_f(void)
{
    if (Cmd_Argc() < 5) {
        Com_Printf("Usage: post_reflection_ab <warmup_seconds> <segment_seconds> <pairs> <condump>\n");
        return;
    }
    memset(&s_reflect_ab, 0, sizeof(s_reflect_ab));
    const float warmup = Q_clipf(Q_atof(Cmd_Argv(1)), 1.0f, 600.0f);
    const float segment = Q_clipf(Q_atof(Cmd_Argv(2)), 1.0f, 60.0f);
    const int pairs = Q_clip(Cmd_Argv(3)[0] ? atoi(Cmd_Argv(3)) : 1, 1, 20);
    s_reflect_ab.warmup_us = (uint64_t)(warmup * 1000000.0f);
    s_reflect_ab.segment_us = (uint64_t)(segment * 1000000.0f);
    s_reflect_ab.segments_total = pairs * 2;
    Q_strlcpy(s_reflect_ab.condump_name, Cmd_Argv(4),
              sizeof(s_reflect_ab.condump_name));
    s_reflect_ab.active = true;
    post_reflection_ab_set_(1);
    Com_Printf("post_reflection_ab armed: warmup=%.1fs segment=%.1fs pairs=%d condump=%s\n",
               warmup, segment, pairs, s_reflect_ab.condump_name);
}

static void post_avfx_perf_reset_state_(void)
{
    /* Preserve active / scenario / target_us so a reset mid-capture
     * restarts cleanly.  Tick handles start_us == 0 as "first call
     * — establish baseline + grace period". */
    s_paf.start_us       = 0;
    s_paf.grace_until_us = 0;
    s_paf.frames         = 0;
    s_paf.histo_count    = 0;
    s_paf.last_us        = 0;
    s_paf.ms_sum_us      = 0;
    s_paf.ms_min_us      = UINT64_MAX;
    s_paf.ms_max_us      = 0;
}

static int cmp_uint32_(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* Print the POST_AVFX_PERF_BEGIN ... POST_AVFX_PERF_END block.
 * Called both from auto-fire at end of Capture and from the explicit
 * post_avfx_perf_snapshot command. */
static void post_avfx_perf_print_block_(void)
{
    int   frames = s_paf.frames;
    if (frames <= 0) {
        Com_Printf("POST_AVFX_PERF_BEGIN\n");
        Com_Printf("scenario=%s  frames=0  (no frames sampled — use post_avfx_perf_capture or wait for samples)\n",
                   s_paf.scenario[0] ? s_paf.scenario : "(unset)");
        Com_Printf("POST_AVFX_PERF_END\n");
        return;
    }

    /* Frame-time stats in microseconds. */
    double ms_avg = (double)s_paf.ms_sum_us / (double)frames * 0.001;
    double ms_min = (double)s_paf.ms_min_us * 0.001;
    double ms_max = (double)s_paf.ms_max_us * 0.001;
    double fps_avg = (ms_avg > 0.0) ? 1000.0 / ms_avg : 0.0;
    double fps_min = (ms_max > 0.0) ? 1000.0 / ms_max : 0.0;   /* min FPS = at max ms */
    double fps_max = (ms_min > 0.0) ? 1000.0 / ms_min : 0.0;   /* max FPS = at min ms */
    double ms_p95  = ms_avg;

    /* p95: sort the captured histogram (up to HISTO_CAP entries),
     * pick the 95th-percentile index.  Sort cost is amortised once
     * at snapshot time; histo write per frame stays O(1). */
    if (s_paf.histo_count > 0) {
        static uint32_t sort_buf[POST_AVFX_PERF_HISTO_CAP];
        int n = s_paf.histo_count;
        memcpy(sort_buf, s_paf.histo_us, (size_t)n * sizeof(uint32_t));
        qsort(sort_buf, (size_t)n, sizeof(uint32_t), cmp_uint32_);
        int idx = (n * 95) / 100;
        if (idx >= n) idx = n - 1;
        ms_p95 = (double)sort_buf[idx] * 0.001;
    }

    /* Map + renderer + AVFX block + VIS block + POSTPROCESS + FOG +
     * WEAPONFX status all pulled from live cvars.  None of these
     * lookups touch hot rendering paths; this block fires once per
     * capture window. */
    const char *map_name = cl.mapname[0] ? cl.mapname : "(no map)";
    /* `cl_avfx_backend 0` = native, `1` = optimized — same labels
     * used elsewhere in capture_mode telemetry. */
    cvar_t *cv_avfx_backend = Cvar_FindVar("cl_avfx_backend");
    int backend_int = cv_avfx_backend ? cv_avfx_backend->integer : 0;

    double elapsed_s = (s_paf.start_us > 0)
                     ? ((double)(Sys_Microseconds() - s_paf.start_us) * 1e-6)
                     : 0.0;
    double target_s = (double)(s_paf.target_us - s_paf.warmup_us) * 1e-6;
    double warmup_s = (double)s_paf.warmup_us * 1e-6;

    /* TZ §"P0 — fix measurement hygiene": all numbers below are
     * scoped to the CURRENT CAPTURE WINDOW.  The window started when
     * `post_avfx_perf_capture` armed; a 500ms grace was skipped at
     * the head to dodge map-load spikes, and at grace-end the
     * harness queued `vis_perf_reset` + `cl_avfx_perf_reset` so the
     * `Average over N frame(s) since reset` block below matches the
     * WINDOW frame count.  Codex 2026-05-15 caveat fix — previously
     * the reset queued at arm time, which leaked grace frames into
     * `vis_perf`'s accumulator. */
    Com_Printf("POST_AVFX_PERF_BEGIN\n");
    Com_Printf("scenario=%s  WINDOW frames=%d  elapsed=%.2fs  target=%.2fs  warmup=%.2fs  histo_used=%d/%d  map=%s  renderer=%s\n",
               s_paf.scenario[0] ? s_paf.scenario : "(unset)",
               frames, elapsed_s, target_s, warmup_s,
               s_paf.histo_count, POST_AVFX_PERF_HISTO_CAP,
               map_name,
               backend_int ? "optimized" : "native");
    Com_Printf("WINDOW FPS avg=%.1f  min=%.1f  max=%.1f  ms_avg=%.3f  ms_min=%.3f  ms_max=%.3f  ms_p95=%.3f\n",
               fps_avg, fps_min, fps_max, ms_avg, ms_min, ms_max, ms_p95);

    /* AVFX line — master toggle / profile / weather renderer / LOD. */
    {
        cvar_t *cv_avfx        = Cvar_FindVar("cl_avfx");
        cvar_t *cv_profile     = Cvar_FindVar("cl_avfx_profile");
        cvar_t *cv_preset      = Cvar_FindVar("cl_avfx_preset");
        cvar_t *cv_render_lod  = Cvar_FindVar("cl_avfx_render_lod");
        cvar_t *cv_weather     = Cvar_FindVar("cl_avfx_weather_renderer");
        cvar_t *cv_gpu_debris  = Cvar_FindVar("cl_avfx_rain_gpu_debris");
        Com_Printf("AVFX cl_avfx=%d  profile=%d  preset=%d  render_lod=%d  weather_renderer=%d  rain_gpu_debris=%d\n",
                   cv_avfx        ? cv_avfx->integer        : 0,
                   cv_profile     ? cv_profile->integer     : 0,
                   cv_preset      ? cv_preset->integer      : 0,
                   cv_render_lod  ? cv_render_lod->integer  : 0,
                   cv_weather     ? cv_weather->integer     : 0,
                   cv_gpu_debris  ? cv_gpu_debris->integer  : -1);
    }

    /* VIS line — highlight master + per-class toggles + batch path. */
    {
        cvar_t *cv_vis_enable   = Cvar_FindVar("cl_vis_enable");
        cvar_t *cv_vis_items    = Cvar_FindVar("cl_vis_items");
        cvar_t *cv_vis_weapons  = Cvar_FindVar("cl_vis_weapons");
        cvar_t *cv_vis_players  = Cvar_FindVar("cl_vis_players");
        cvar_t *cv_vis_overlay_batch = Cvar_FindVar("cl_vis_overlay_batch");
        cvar_t *cv_vis_overlay_debug = Cvar_FindVar("r_vis_overlay_debug_mode");
        cvar_t *cv_vis_overlay_lite  = Cvar_FindVar("gl_vis_overlay_lite");
        Com_Printf("VIS cl_vis_enable=%d  items=%d  weapons=%d  players=%d  overlay_batch=%d  overlay_lite=%d  overlay_debug=%d\n",
                   cv_vis_enable        ? cv_vis_enable->integer        : 0,
                   cv_vis_items         ? cv_vis_items->integer         : 0,
                   cv_vis_weapons       ? cv_vis_weapons->integer       : 0,
                   cv_vis_players       ? cv_vis_players->integer       : 0,
                   cv_vis_overlay_batch ? cv_vis_overlay_batch->integer : 0,
                   cv_vis_overlay_lite  ? cv_vis_overlay_lite->integer  : 0,
                   cv_vis_overlay_debug ? cv_vis_overlay_debug->integer : 0);
    }

    /* POSTPROCESS line — bloom / sharpen / grading / waterwarp / scale path. */
    {
        cvar_t *cv_bloom            = Cvar_FindVar("gl_bloom");
        cvar_t *cv_bloom_sigma      = Cvar_FindVar("gl_bloom_sigma");
        cvar_t *cv_bloom_strength   = Cvar_FindVar("gl_bloom_strength");
        cvar_t *cv_bloom_threshold  = Cvar_FindVar("gl_bloom_threshold");
        cvar_t *cv_sharpen          = Cvar_FindVar("gl_sharpen");
        cvar_t *cv_post_profile     = Cvar_FindVar("gl_post_profile");
        cvar_t *cv_post_contrast    = Cvar_FindVar("gl_post_contrast");
        cvar_t *cv_post_vibrance    = Cvar_FindVar("gl_post_vibrance");
        cvar_t *cv_post_temperature = Cvar_FindVar("gl_post_temperature");
        cvar_t *cv_render_scale     = Cvar_FindVar("vid_render_scale");
        cvar_t *cv_render_scale_path = Cvar_FindVar("vid_render_scale_path");
        Com_Printf("POSTPROCESS bloom=%d  bloom_sigma=%.2f  bloom_strength=%.2f  bloom_threshold=%.2f  sharpen=%.2f\n"
                   "            grading_profile=%d  contrast=%.2f  vibrance=%.2f  temperature=%.2f\n"
                   "            render_scale=%d  render_scale_path=%d\n",
                   cv_bloom            ? cv_bloom->integer            : 0,
                   cv_bloom_sigma      ? cv_bloom_sigma->value        : 0.0f,
                   cv_bloom_strength   ? cv_bloom_strength->value     : 0.0f,
                   cv_bloom_threshold  ? cv_bloom_threshold->value    : 0.0f,
                   cv_sharpen          ? cv_sharpen->value            : 0.0f,
                   cv_post_profile     ? cv_post_profile->integer     : 0,
                   cv_post_contrast    ? cv_post_contrast->value      : 1.0f,
                   cv_post_vibrance    ? cv_post_vibrance->value      : 0.0f,
                   cv_post_temperature ? cv_post_temperature->value   : 0.0f,
                   cv_render_scale     ? cv_render_scale->integer     : 100,
                   cv_render_scale_path? cv_render_scale_path->integer: 0);
    }

    /* FOG line — usefog flag + density + height-fog. */
    {
        cvar_t *cv_usefog       = Cvar_FindVar("usefog");
        cvar_t *cv_gl_fog       = Cvar_FindVar("gl_fog");
        cvar_t *cv_fog_density  = Cvar_FindVar("usefog_density");
        cvar_t *cv_fog_color    = Cvar_FindVar("usefog_color");
        cvar_t *cv_fog_height   = Cvar_FindVar("usefog_height");
        cvar_t *cv_fog_skyfade  = Cvar_FindVar("usefog_skyfade");
        Com_Printf("FOG usefog=%d  gl_fog=%d  density=%.4f  color=%s  height=%.1f  skyfade=%.2f\n",
                   cv_usefog       ? cv_usefog->integer       : 0,
                   cv_gl_fog       ? cv_gl_fog->integer       : 0,
                   cv_fog_density  ? cv_fog_density->value    : 0.0f,
                   cv_fog_color    ? cv_fog_color->string     : "(unset)",
                   cv_fog_height   ? cv_fog_height->value     : 0.0f,
                   cv_fog_skyfade  ? cv_fog_skyfade->value    : 0.0f);
    }

    /* WEAPONFX line — master + per-component toggles. */
    {
        cvar_t *cv_wfx_enable        = Cvar_FindVar("cl_weaponfx_vis_enable");
        cvar_t *cv_wfx_projectiles   = Cvar_FindVar("cl_weaponfx_vis_projectiles");
        cvar_t *cv_wfx_muzzle_light  = Cvar_FindVar("cl_weaponfx_vis_muzzle_light");
        cvar_t *cv_wfx_trails        = Cvar_FindVar("cl_weaponfx_vis_trails");
        cvar_t *cv_wfx_impacts_w     = Cvar_FindVar("cl_weaponfx_vis_impact_wall");
        cvar_t *cv_wfx_impacts_f     = Cvar_FindVar("cl_weaponfx_vis_impact_flesh");
        cvar_t *cv_wfx_expl_visual   = Cvar_FindVar("cl_weaponfx_vis_explosion_visual");
        cvar_t *cv_wfx_expl_light    = Cvar_FindVar("cl_weaponfx_vis_explosion_light");
        Com_Printf("WEAPONFX master=%d  projectiles=%d  muzzle_light=%d  trails=%d\n"
                   "         impacts=wall:%d/flesh:%d  expl_visual=%d  expl_light=%d\n",
                   cv_wfx_enable        ? cv_wfx_enable->integer        : 0,
                   cv_wfx_projectiles   ? cv_wfx_projectiles->integer   : 0,
                   cv_wfx_muzzle_light  ? cv_wfx_muzzle_light->integer  : 0,
                   cv_wfx_trails        ? cv_wfx_trails->integer        : 0,
                   cv_wfx_impacts_w     ? cv_wfx_impacts_w->integer     : 0,
                   cv_wfx_impacts_f     ? cv_wfx_impacts_f->integer     : 0,
                   cv_wfx_expl_visual   ? cv_wfx_expl_visual->integer   : 0,
                   cv_wfx_expl_light    ? cv_wfx_expl_light->integer    : 0);
    }

    Com_Printf("POST_AVFX_PERF_END\n");
}

/* Queue the existing diagnostic dump commands + optional condump.
 * Cbuf processes them on the next command-buffer drain, which is
 * the same frame's input pump.  The POST_AVFX_PERF block already
 * printed synchronously above is in the console buffer before
 * these queued commands append their output, so a final condump
 * captures everything in one file. */
static void post_avfx_perf_queue_dumps_and_condump_(void)
{
    Cbuf_AddText(&cmd_buffer, "vis_perf\n");
    Cbuf_AddText(&cmd_buffer, "gl_visual_fx_info\n");
    Cbuf_AddText(&cmd_buffer, "cl_avfx_perf_snapshot\n");
    Cbuf_AddText(&cmd_buffer, "cl_avfx_info\n");
    Cbuf_AddText(&cmd_buffer, "gl_render_scale_info\n");
    Cbuf_AddText(&cmd_buffer, "weaponfx_info\n");
    Cbuf_AddText(&cmd_buffer, "cl_vis_items_info\n");
    if (s_paf.condump_name[0]) {
        char buf[256];
        Q_snprintf(buf, sizeof(buf),
                   "condump %s\n",
                   s_paf.condump_name);
        Cbuf_AddText(&cmd_buffer, buf);
    } else {
        /* No condump name → leave the dump in console for PO to
         * manually condump <name> if they want a file. */
        Cbuf_AddText(&cmd_buffer, "echo \"POST_AVFX_PERF: no condump filename given; use: condump <file>\"\n");
    }
    if (s_paf.next_command[0]) {
        Cbuf_AddText(&cmd_buffer, s_paf.next_command);
        Cbuf_AddText(&cmd_buffer, "\n");
    }
}

/* Per-frame tick hook.  Called from CL_Frame after R_FRAMES++ when
 * a render frame fired.  Inactive case is a single load+branch.
 *
 * Capture is duration-based: PO walks for N seconds wall-clock,
 * then the harness auto-fires.  Switched from frame-based 2026-05-14
 * after PO's first run on fast hardware hit 1200 frames in ~1.9 sec
 * → instant fire, no walk time.  Seconds-based budget makes the
 * "20-30 sec walk" instruction work consistently across the FPS
 * spectrum (60 → 600+). */
void CL_PostAvfxPerf_Tick(void)
{
    const uint64_t tick_now_us = Sys_Microseconds();
    post_reflection_ab_tick_(tick_now_us);
    if (!s_paf.active)
        return;

    uint64_t now_us = tick_now_us;

    /* First tick after Capture arm — establish baseline + grace window. */
    if (s_paf.start_us == 0) {
        s_paf.start_us       = now_us;
        s_paf.grace_until_us = now_us + s_paf.warmup_us;
        s_paf.last_us        = now_us;
        return;
    }

    /* Inside the grace window: keep `last_us` rolling so the delta
     * crossing into the steady-state phase is correct, but do NOT
     * record samples — first frame after map load has a load spike
     * (model paging / texture warmup / BSP cache) that would
     * dominate ms_max / p95. */
    if (now_us < s_paf.grace_until_us) {
        s_paf.last_us = now_us;
        return;
    }

    /* Q2PRO-X 2026-05-15 (Codex P0 caveat) — defer the diagnostic
     * counter reset to the exact grace-end transition.  When the
     * resets were queued from Capture_f, Cbuf drained them 1-2 frames
     * in (well before grace_until_us), so the ~500 grace frames that
     * the harness skipped were nonetheless counted in vis_perf's
     * "Average over N frames since reset" — leading to the
     * `WINDOW frames=24002 vs vis_perf=24414` mismatch in the P0
     * dense rebaseline.  Queue the resets here on the first
     * post-grace tick and skip THIS frame's delta so the Cbuf drain
     * lands cleanly before the first recorded frame. */
    if (s_paf.hygiene_reset_pending) {
        Cbuf_AddText(&cmd_buffer, "vis_perf_reset\n");
        Cbuf_AddText(&cmd_buffer, "cl_avfx_perf_reset\n");
        s_paf.hygiene_reset_pending = 0;
        s_paf.last_us = now_us;
        return;
    }

    uint64_t delta = now_us - s_paf.last_us;
    s_paf.last_us = now_us;

    /* Guard against pathological deltas (e.g., paused game, alt-tab). */
    if (delta > 0 && delta <= 2000000ULL) {
        s_paf.frames++;
        s_paf.ms_sum_us += delta;
        if (delta < s_paf.ms_min_us) s_paf.ms_min_us = delta;
        if (delta > s_paf.ms_max_us) s_paf.ms_max_us = delta;
        if (s_paf.histo_count < POST_AVFX_PERF_HISTO_CAP) {
            s_paf.histo_us[s_paf.histo_count++] = (uint32_t)delta;
        }
    }

    /* Auto-fire when the elapsed wall-clock budget is consumed. */
    if (s_paf.target_us > 0 && (now_us - s_paf.start_us) >= s_paf.target_us) {
        post_avfx_perf_print_block_();
        post_avfx_perf_queue_dumps_and_condump_();
        s_paf.active = 0;
    }
}

static void CL_PostAvfxPerf_Snapshot_f(void)
{
    post_avfx_perf_print_block_();
}

static void CL_PostAvfxPerf_Reset_f(void)
{
    post_avfx_perf_reset_state_();
    Com_Printf("post_avfx_perf: sampler reset (scenario='%s' target=%.1fs active=%d)\n",
               s_paf.scenario, (double)s_paf.target_us * 1e-6, s_paf.active);
}

static void CL_PostAvfxPerf_Capture_f(void)
{
    int argc = Cmd_Argc();
    if (argc < 3) {
        Com_Printf("Usage: post_avfx_perf_capture <scenario_name> <seconds> [condump_name] [next_command] [warmup_seconds]\n"
                   "  scenario_name : short label printed in POST_AVFX_PERF block (max %d chars)\n"
                   "  seconds       : wall-clock duration to sample before auto-fire (0.5..600 typical;\n"
                   "                  500ms grace skipped at start to dodge map-load spike)\n"
                   "  condump_name  : optional output file written by `condump <name>` (engine\n"
                   "                  places it under baseq2/condumps/<name>)\n"
                   "  next_command   : optional quoted command executed after diagnostics and condump\n"
                   "  warmup_seconds : excluded settling time before the measured window (default 0.5)\n",
                   POST_AVFX_PERF_NAME_MAX - 1);
        return;
    }
    const char *scenario = Cmd_Argv(1);
    float seconds = Q_atof(Cmd_Argv(2));
    const char *condump = (argc >= 4) ? Cmd_Argv(3) : "";
    const char *next_command = (argc >= 5) ? Cmd_Argv(4) : "";
    float warmup_seconds = (argc >= 6) ? Q_atof(Cmd_Argv(5)) : 0.5f;

    if (seconds <= 0.0f) {
        Com_Printf("post_avfx_perf_capture: seconds must be > 0 (got %s)\n", Cmd_Argv(2));
        return;
    }
    if (seconds > 600.0f) seconds = 600.0f;  /* sanity cap @ 10 min */
    warmup_seconds = Q_clipf(warmup_seconds, 0.5f, 600.0f);

    Q_strlcpy(s_paf.scenario, scenario, sizeof(s_paf.scenario));
    Q_strlcpy(s_paf.condump_name, condump, sizeof(s_paf.condump_name));
    Q_strlcpy(s_paf.next_command, next_command, sizeof(s_paf.next_command));
    s_paf.warmup_us = (uint64_t)(warmup_seconds * 1000000.0f);
    s_paf.target_us = (uint64_t)((seconds + warmup_seconds) * 1000000.0f);
    s_paf.active    = 1;
    post_avfx_perf_reset_state_();
    /* P0 hygiene fix (Codex 2026-05-15): defer the reset Cbuf to the
     * first post-grace tick rather than queuing here, so the reset
     * lands at the WINDOW start instead of contaminating vis_perf
     * with ~500 grace frames.  See CL_PostAvfxPerf_Tick. */
    s_paf.hygiene_reset_pending = 1;

    Com_Printf("post_avfx_perf_capture armed: scenario='%s' sample=%.1fs warmup=%.1fs%s%s%s%s\n",
               s_paf.scenario, seconds, warmup_seconds,
               condump[0] ? " condump=" : "",
               condump[0] ? condump     : "",
               next_command[0] ? " next=" : "",
               next_command[0] ? next_command : "");
    Com_Printf("vis_perf_reset + cl_avfx_perf_reset will fire at grace-end so dump shows window data only.\n");
    Com_Printf("Walk the test scene; auto-fires + dumps after the duration is consumed.\n");
}

void CL_PostAvfxPerf_Init(void)
{
    Cmd_AddCommand("frame_capture", CL_FrameCapture_Start_f);
    Cmd_AddCommand("frame_capture_stop", CL_FrameCapture_Stop_f);
    Cmd_AddCommand("frame_capture_mark", CL_FrameCapture_Mark_f);
    memset(&s_paf, 0, sizeof(s_paf));
    s_paf.ms_min_us = UINT64_MAX;
    Cmd_AddCommand("post_avfx_perf_capture",  CL_PostAvfxPerf_Capture_f);
    Cmd_AddCommand("post_avfx_perf_snapshot", CL_PostAvfxPerf_Snapshot_f);
    Cmd_AddCommand("post_avfx_perf_reset",    CL_PostAvfxPerf_Reset_f);
    Cmd_AddCommand("post_reflection_ab",      CL_PostReflectionAb_f);
}
