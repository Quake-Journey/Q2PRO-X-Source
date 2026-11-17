/*
Q2PRO-X — session-only diagnostic cvar REGISTRY (dependency-light).

Deliberately free of engine headers: `src/common/q2prox_config_ownership.c`
classifies session-only names before anything else, and that module is compiled
standalone by the migration fixture harness.  Only the name table and the exact
lookup live here; flag application and reporting need the cvar layer and stay
in `q2prox_session_only.c`.

See `inc/common/q2prox_session_only.h` for the binding PO rule of 2026-08-09.
*/

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static int q2px_so_stricmp_(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = (unsigned char)*a++, cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb)
            return ca - cb;
    }
    return (unsigned char)*a - (unsigned char)*b;
}


static const char *const q2px_session_only_names_[] = {
    /* Explicit transient UI mode (PO 2026-10-30), not a diagnostic. Same
     * no-cfg/no-archive lifecycle; UI reload must not reset the live mode. */
    "ui_personal_menu_edit",
    "cl_modui_debug",

    /* -- client input / prediction instrumentation ----------------------- */
    "cl_fixedmove_debug",              /* the tester-visible per-frame spam */
    "cl_fixedmove_wait_debug",
    "cl_predict_debug",
    "cl_input_debug",
    "cl_mouse_debug",                  /* mouse source/grab/acceleration/recentre log */
    "cl_otx_update_source",            /* OpenTDM-X updater test source (loopback fixtures) */
    "cl_otx_update_test_slow_ms",      /* OpenTDM-X updater test pause (loopback fixtures only) */
    "cl_viewbob_trace",
    "cl_vis_highlight_fixture",
    "showclamp",

    /* -- non-interactive acceptance safety -------------------------------- */
    "vid_test_no_activate",

    /* -- client networking / session telemetry --------------------------- */
    "cl_laghax_debug",
    "cl_ping_adapt_debug",
    "cl_serverfps_debug",              /* Beta12.1 update-rate negotiation log */
    "cl_net_clientport_autoprobe_verbose",
    "cl_http_debug",
    "cl_showpackets",
    "cl_shownet",
    "cl_showmiss",
    "showpackets",
    "showdrop",
    "cl_q2px_rail_debug",
    "net_log_enable",
    "net_log_name",
    "net_log_flush",

    /* -- Network God: debug gates ---------------------------------------- */
    "cl_network_god_debug",
    "cl_network_god_jitter_debug",
    "cl_network_god_guardian_debug",

    /* Network God overlay, HUD, traffic and report preferences are ordinary
     * user-facing product settings.  They are intentionally NOT listed here:
     * network_god.c registers them GLOBAL+ARCHIVE, so they survive restart and
     * receive the truthful (G) menu badge.  Only the three explicit *_debug
     * gates above are current-session diagnostics. */

    /* -- Network Lab: synthetic fault injection --------------------------- */
    /* The arming command is deliberately transient already; the RECIPE and the
     * remote permission must not survive a restart either. */
    "cl_network_lab_direction",
    "cl_network_lab_delay_ms",
    "cl_network_lab_jitter_ms",
    "cl_network_lab_jitter_distribution",
    "cl_network_lab_loss_pct",
    "cl_network_lab_loss_model",
    "cl_network_lab_burst_mean",
    "cl_network_lab_reorder_pct",
    "cl_network_lab_reorder_window",
    "cl_network_lab_bandwidth_kbps",
    "cl_network_lab_seed",
    "cl_network_lab_allow_remote",
    "cl_network_lab_debug",

    /* -- Performance & Budget HUD: instrumentation ------------------------ */
    /* Enabling the master costs a four-frame CPU sample burst and GPU queries;
     * the layout/selector companions are only meaningful while it is on. */
    "cl_perf_hud",
    "cl_perf_hud_interval",
    "cl_perf_hud_alpha",
    "cl_perf_hud_scale",
    "cl_perf_hud_x",
    "cl_perf_hud_y",
    "cl_perf_hud_pillarbox_workspace",
    "cl_perf_hud_ingame_only",
    "cl_perf_hud_show_in_menu",
    "cl_perf_hud_active_only",
    "cl_perf_hud_show_cost",
    "cl_perf_hud_show_budget",
    "cl_perf_hud_show_cpu",
    "cl_perf_hud_show_gpu",
    "cl_perf_hud_show_general",
    "cl_perf_hud_show_lighting",
    "cl_perf_hud_show_avfx",
    "cl_perf_hud_metrics_blackhole",
    "cl_perf_hud_metrics_fog_clouds",
    "cl_perf_hud_metrics_postprocess_misc",
    "cl_perf_hud_metrics_reflections",
    "cl_perf_hud_metrics_sky_celestial",
    "cl_perf_hud_metrics_surface_materials",
    "cl_perf_hud_metrics_water_puddles",
    "cl_perf_hud_metrics_weather_particles",

    /* -- demo / director / analytics diagnostics -------------------------- */
    "cl_demo_analytics_debug",
    "cl_demoplayer_nextfrag_debug",

    /* -- single-player mutator / weapon / item diagnostics ---------------- */
    "cl_sp_mutate_liquid_swap_debug",
    "cl_sp_mutate_debug",
    "cl_sp_monster_avfx_debug",
    "cl_weapon_anim_debug",
    "cl_it_debug",
    "cl_it_world_debug",
    "cl_pickup_icon_debug",
    "cl_translate_debug",
    "cl_vis_player_parts_debug",
    "loc_trace",

    /* -- audio diagnostics ------------------------------------------------ */
    "al_eax_debug",
    "cl_music_online_debug",
    "s_testsound",
    "s_show",

    /* -- screen overlays / graphs (debug builds included) ------------------ */
    "scr_showstats",
    "scr_showpmove",
    "scr_showturtle",
    "scr_lag_x",
    "scr_lag_y",
    "scr_lag_draw",
    "scr_lag_min",
    "scr_lag_max",
    "ui_debug",
    "netgraph",
    "timegraph",
    "debuggraph",
    "graphheight",
    "graphscale",
    "graphshift",
    "cl_stats",
    "cl_testblend",
    "cl_testparticles",
    "cl_testentities",
    "cl_testlights",

    /* -- renderer diagnostics and A/B escape hatches ---------------------- */
    "gl_print_capabilities",           /* default flips to 0, see below */
    "gl_gpu_timers",
    "gl_shader_prewarm_verbose",
    "r_frame_spike_threshold_ms",
    "r_diag_present",
    "gl_vis_overlay_lite",
    "r_vis_overlay_debug_mode",
    "r_vis_overlay_quality_fuse",
    "r_vis_overlay_isolate",
    "gl_avfx_reflect_mask_partial_ubo",
    "gl_hdr_output_debug",
    "vid_hdr_transition_fault",
    "gl_hdr_debug",
    "gl_postfx_debug",
    "gl_showtris",
    "gl_showorigins",
    "gl_showtearing",
    "gl_showbloom",
    "gl_showstats",
    "gl_showscrap",
    "gl_showerrors",
    "gl_test",
    "gl_emissive_lights_debug",
    "gl_bsp_tess_debug",
    "gl_bsp_tess_force_fallback",
    "gl_item_pose_debug",
    "gl_debug",
    "gl_debug_linewidth",
    "gl_debug_distfrac",

    /* -- AVFX diagnostics, traces and development escape hatches ---------- */
    "cl_avfx_perf",
    "cl_avfx_perf_interval_ms",
    "cl_avfx_perf_spike_ms",
    "cl_avfx_flow_view_anchor",
    "cl_avfx_rain_flow_debug",
    "cl_avfx_rain_flow_debug_radius",
    "cl_avfx_rain_flow_debug_alpha",
    "cl_avfx_rain_puddle_cascade_field_debug",
    "cl_avfx_rain_puddle_specular_debug",
    "cl_avfx_volfog_debug",
    "cl_avfx_volclouds_debug",
    "cl_avfx_flashlight_shadow_debug",
    "cl_avfx_mr_mask_debug",
    "cl_avfx_freeze_trace",
    "cl_avfx_no_contact_debug",
    "cl_avfx_planet_reflection_debug",
    "cl_avfx_snow_mesh_legacy_debug",
    "cl_avfx_snow_gpu_mesh_debug",
    "cl_avfx_snow_gpu_material_debug_mode",
    "cl_avfx_snow_gpu_uzory_debug",
    "cl_avfx_snow_gpu_debug",
    "cl_avfx_snow_gpu_mesh_suppress_flat",
    "cl_avfx_snow_gpu_mesh_dev",
    "cl_avfx_snow_gpu_dbg9_small_override",
    "cl_avfx_snow_ordinary_debug",
    "cl_avfx_world_debug",
    "cl_avfx_weapon_impact_debug",
    "cl_avfx_blackhole_debug",
    "cl_avfx_stars_sync_debug",
    "cl_avfx_blackhole_capture_debug",
    "cl_avfx_surface_mirror_debug",
    "cl_avfx_surface_materials_debug",

    /* -- filesystem / platform / server / core diagnostics ---------------- */
    "fs_debug",
    "fs_fuzz_factor",
    "fs_fuzz_filter",
    "sys_game32_bridge_debug",
    "sys_viewlog",
    "sys_disablecrashdump",
    "sv_debug",
    "sv_pad_packets",
    "mvd_shownet",
    "developer",
    "host_speeds",
    "logfile",
    "logfile_flush",
    "logfile_name",
    "logfile_prefix",
    "timedemo",
    "com_debug_break",
    "com_fatal_error",

    /* -- mixed-use SPLITS: the diagnostic half only ----------------------- */
    /* Each production cvar below keeps its persistent value domain; only the
     * separate diagnostic control is session-only, so a temporary developer
     * mode can never overwrite the user's saved preference. */
    "cl_predict_player_debug",         /* split out of cl_predict_player 2 */
    "gl_dsa_paths_debug",              /* split out of gl_dsa_paths 2 */
    "vid_desktop_fullscreen_margin_debug",
    "cl_vis_overlay_batch_debug",

    /* -- corrective-pass instruments (Codex 2026-08-09 review) ------------- */
    /* Fault injectors and trace probes for the compiled fixtures.  Every one
     * is a one-shot or read-only instrument: a cfg must never arm them. */
    "vid_debug_fail_first_init",       /* Win32 fixture: force real driver fallback */
    "cl_q2prox_startup_intro_trace",   /* first-120-presents stage-hash trace */
    "cl_q2prox_startup_intro_trace_red", /* deliberately skip the compositor restore */

    /* -- Demo Library / Game Statistics ----------------------------------- */
    "cl_game_stats_debug",             /* worker and cache tracing; never archived */

    /* -- AVFX Surface Volumes --------------------------------------------- */
    /* The family's ONLY diagnostic control: it tints the volume by coverage so
     * an overdraw problem is visible.  It is rejected when read from a cfg and
     * never written by any config/preset/custom writer, so after a restart it
     * is off unless the player enables it again in the new session. */
    "cl_avfx_surface_volumes_debug",

    /* -- Player Contact Effects (Q2PRO-X 1.6) ------------------------------ */
    /* The layer's ONLY two diagnostic controls.  Both cost exactly zero while
     * off: no probe, counter print, trace or timer runs, and neither name ever
     * enters a cfg, a contact preset, the contact schema or any writer.  After
     * a restart they are off unless the player enables them again in the new
     * session. */
    "cl_avfx_contact_debug",
    "cl_avfx_contact_profile",

    /* -- local-SP Snake combat --------------------------------------------- */
    /* The feature's ONLY diagnostic control.  It gates rate-limited session and
     * outcome tracing on both sides of the bridge; the product controls it
     * describes are all archived normally.  Rejected when read from a cfg and
     * never written by any config / preset / custom writer, so after a restart it
     * is off unless the player enables it again in the new session. */
    "cl_sp_avfx_snake_combat_debug",
    "cl_sp_avfx_snake_combat_trace",

    /* -- window activation / client sync tracing (Q2PRO-X 1.6) ------------- */
    /* The PCE-era `window activation:` and `sync mode:` lines are pure
     * observation of a transition that happens anyway, and they printed
     * unconditionally - the PO saw spontaneous console spam on every Alt+Tab.
     * One control now gates BOTH.  While it is off the activation logger
     * returns before it queries the foreground window at all, and the sync
     * ring keeps recording for `cl_sync_info`; only the live print is
     * silenced.  Never archived, never in a config or preset. */
    "vid_activation_debug",

    /* -- OpenAL loader / 32-bit audio helper qualification (1.6 Final HF1) -- */
    /* Developer overrides that load another OpenAL library, start another
     * helper program or inject faults.  A config file, a server or RCON must
     * never reach them (Fable review B1): only the command line, the local
     * console and the menu. */
    "al_test_library",
    "al_bridge_test_library",
    "al_bridge_test_helper",
    "al_bridge_test_fault",
    "al_bridge_debug",
    /* HF1 round 7: the switch on the 32-bit page; derived from al_provider,
     * which is the saved choice.  Never in a config. */
    "al_bridge_on",
    /* HF1 round 5: the local file the online player reads instead of the
     * network in qualification runs (with snd_qualification only). */
    "snd_hf1_online_file",
    "snd_hf1_follow_at_ms",
};

#define Q2PX_SESSION_ONLY_COUNT \
    ((int)(sizeof(q2px_session_only_names_) / sizeof(q2px_session_only_names_[0])))

bool Q2PROX_SessionOnly_IsName(const char *name)
{
    if (!name || !name[0])
        return false;
    for (int i = 0; i < Q2PX_SESSION_ONLY_COUNT; i++) {
        if (!q2px_so_stricmp_(name, q2px_session_only_names_[i]))
            return true;
    }
    return false;
}

int Q2PROX_SessionOnly_Count(void)
{
    return Q2PX_SESSION_ONLY_COUNT;
}

const char *Q2PROX_SessionOnly_NameAt(int index)
{
    if (index < 0 || index >= Q2PX_SESSION_ONLY_COUNT)
        return NULL;
    return q2px_session_only_names_[index];
}
