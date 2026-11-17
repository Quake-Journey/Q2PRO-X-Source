/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

/* Q2PRO-X 1.4 HDR-6B/GW1 — forward decl for the optional float-config hook. */
struct vid_hdr_float_config_info_s;

/* Q2PRO-X 2026-08-09 — outcome of ONE present attempt.  Returning void made
 * a failed swap indistinguishable from a visible frame, so a progress
 * counter built on it counted attempts.  `native` carries the backend's own
 * error code (eglGetError / GetLastError) when ok is false. */
typedef struct {
    bool            ok;
    unsigned long   native;
} vid_present_result_t;

typedef struct {
    const char *name;

    bool (*probe)(void);
    bool (*init)(void);
    void (*shutdown)(void);
    void (*fatal_shutdown)(void);
    void (*pump_events)(void);

    char *(*get_mode_list)(void);
    int (*get_dpi_scale)(void);
    void (*set_mode)(void);
    void (*update_gamma)(const byte *table);

    void *(*get_proc_addr)(const char *sym);
    vid_present_result_t (*swap_buffers)(void);
    void (*swap_interval)(int val);

    char *(*get_selection_data)(void);
    char *(*get_clipboard_data)(void);
    void (*set_clipboard_data)(const char *data);

    bool (*init_mouse)(void);
    void (*shutdown_mouse)(void);
    void (*grab_mouse)(bool grab);
    void (*warp_mouse)(int x, int y);
    bool (*get_mouse_motion)(int *dx, int *dy);

    // Q2PRO-X OLED Round 4d: request the backend to put the display
    // into DPMS standby (on == false) or wake it back up (on == true).
    // Used by the OLED idle dim state machine to physically stop the
    // monitor from emitting any light during the HOLD_DARK phase on
    // OLED displays, where even a literal zero-signal framebuffer
    // still shows as grey against pillarbox bars that are off-pixels.
    // Optional — platforms without a safe DPMS hook may leave the
    // pointer NULL, in which case the OLED idle dim falls back to
    // the software-only hardware-clear behaviour from Round 4c.
    void (*set_monitor_power)(bool on);

    /* Optional platform-owned heartbeat for driver calls that can block the GL
     * thread long enough that the in-context loading animation cannot repaint. */
    void (*set_shader_compile_heartbeat)(bool active, const char *label);

    /* Optional one-shot startup helper. The client calls this only after a
     * complete main-menu or active-map frame has been presented. */
    bool (*force_foreground)(void);

    // Q2PRO-X 1.4 HDR-6A: report the backend's HDR surface-colorspace
    // extension support as a VID_HDR_CS_* bitmask (diagnostic only —
    // 6A changes no presentation behavior).  Optional: backends with
    // no EGL/colorspace path (win32wgl, non-Windows) leave this NULL
    // and gl_hdr_info prints "n/a".
    unsigned (*get_hdr_colorspace_caps)(void);

    // Q2PRO-X 1.4 HDR-6B/GW1: report the backend's FLOAT pixel-format
    // (FP16 surface) capability.  Initially this was the ANGLE D3D11 route
    // (EGL_EXT_pixel_format_float -> R16G16B16A16_FLOAT swapchain, composed
    // by Windows as scRGB); win32wgl also uses the same contract when
    // WGL_ARB_pixel_format_float exposes a float window pixel format.
    // Fills *out and returns true when the backend can answer (display live).
    // Optional: backends without a float-window path leave this NULL.
    bool (*get_hdr_float_config_info)(struct vid_hdr_float_config_info_s *out);
} vid_driver_t;

// Q2PRO-X 1.4 HDR-6B/GW1 — backend float pixel-format (FP16) capability info.
typedef struct vid_hdr_float_config_info_s {
    bool ext_pixel_format_float;    // EGL_EXT_pixel_format_float or WGL_ARB_pixel_format_float advertised
    int  float_window_configs;      // # of float window configs (any size)
    bool ext_colorspace;            // WGL_EXT_colorspace advertised (WGL only)
    bool have_best;                 // best 16-bit RGBA candidate found
    int  best_r, best_g, best_b, best_a;
    int  best_depth, best_stencil, best_samples;
    bool current_config_known;      // active window config component type queried
    bool current_config_float;      // active window config is FLOAT (FP16 surface)
    int  current_r, current_g, current_b, current_a;
    int  current_depth, current_stencil, current_samples;
    bool current_colorspace_known;  // WGL_COLORSPACE_EXT query succeeded
    int  current_colorspace;        // WGL_COLORSPACE_*_EXT value (WGL only)
    int  matching_fp16_configs;     // FP16 configs matching current depth/stencil/MSAA
    bool have_matching;             // representative matching FP16 config found
    int  matching_r, matching_g, matching_b, matching_a;
    int  matching_depth, matching_stencil, matching_samples;
    // Q2PRO-X 1.4 HDR-6B/GW1 — FP16 surface selection decision (single source of
    // truth for gl_hdr_info + the renderer; recorded by the video backend at
    // surface-creation time, never re-derived).
    bool fp16_selected;             // the ACTIVE surface was created from an FP16 config
    int  fp16_fail_reason;          // VID_FP16_* why not (when gates were attempted)

    /* Q2PRO-X 1.5: native-WGL regular-surface precision decision, captured
     * before SetPixelFormat and reported by gl_hdr_info. Other backends leave
     * these fields zero. */
    bool sdr_target_known;
    unsigned sdr_target_bits_per_color;
    char sdr_target_device[32];
    char sdr_target_selection[32];
    bool sdr_target_primary_fallback;
    int  sdr_colorbits_requested;
    bool sdr_colorbits_auto;
    bool sdr_rgb10a2_wanted;
    bool sdr_rgb10a2_selected;
    int  sdr_pixel_format;
    int  sdr_requested_samples;
    int  sdr_selected_samples;
    int  sdr_fallback_reason;
} vid_hdr_float_config_info_t;

#define VID_WGL_SDR_RGB8_POLICY             1
#define VID_WGL_SDR_RGB10A2_SELECTED        2
#define VID_WGL_SDR_TARGET_UNKNOWN          3
#define VID_WGL_SDR_RGB10A2_UNAVAILABLE     4
#define VID_WGL_SDR_TRUE_HDR_FP16            5

// Q2PRO-X 1.4 HDR-6B — fp16_fail_reason values (mirrors the Codex 8-reason
// vocabulary for the backend-owned part of the ladder; the cvar/Windows-HDR
// reasons are derived in gl_hdr_info from cvars + the DXGI probe).
#define VID_FP16_NOT_ATTEMPTED      0   // gates off / not evaluated (e.g. gl_hdr_output 0)
#define VID_FP16_OK                 1   // FP16 window surface selected
#define VID_FP16_NOT_ANGLE_D3D11    2   // active path is not ANGLE D3D11
#define VID_FP16_NO_FLOAT_EXT       3   // backend float pixel-format extension missing / no float configs
#define VID_FP16_NO_FP16_SURFACE    4   // float config select/verify failed (incl. stencil/MSAA shape)
#define VID_FP16_WINDOWS_HDR_OFF    5   // DXGI probe said Windows HDR inactive at init
#define VID_FP16_DISPLAY_NOT_HDR    6   // DXGI probe could not establish HDR (status != OK)
#define VID_FP16_DEFERRED_NO_MAP    7   // native WGL: defer FP16 surface until a world/demo is active

// Q2PRO-X 1.4 HDR-6A — backend HDR surface-colorspace capability bits
// returned by vid->get_hdr_colorspace_caps() (EGL extension presence).
#define VID_HDR_CS_KHR_GL_COLORSPACE    BIT(0)  // EGL_KHR_gl_colorspace
#define VID_HDR_CS_SCRGB                BIT(1)  // EGL_EXT_gl_colorspace_scrgb
#define VID_HDR_CS_SCRGB_LINEAR         BIT(2)  // EGL_EXT_gl_colorspace_scrgb_linear
#define VID_HDR_CS_BT2020_LINEAR        BIT(3)  // EGL_EXT_gl_colorspace_bt2020_linear
#define VID_HDR_CS_BT2020_PQ            BIT(4)  // EGL_EXT_gl_colorspace_bt2020_pq

// Q2PRO-X 1.4 HDR-6A — result of the Windows/DXGI display-HDR probe
// (win_get_dxgi_hdr_info() in src/windows/client.c).  Plain C types only
// so this header stays platform-clean; the probe runs fresh per call
// (no cached topology).  Sanctioned call sites — NEVER per-frame (Codex
// HDR-6C binding): gl_hdr_info, the egl.c HDR-6B gate at vid_restart,
// and screenshotjxr's presentation-match scale.
typedef enum {
    VID_HDR_PROBE_OK              = 0,
    VID_HDR_PROBE_NO_WINDOW       = 1,  // window not created yet
    VID_HDR_PROBE_NO_DXGI         = 2,  // dxgi.dll / CreateDXGIFactory1 unavailable
    VID_HDR_PROBE_NO_OUTPUT6      = 3,  // IDXGIOutput6 QI failed (pre-Win10-1703): HDR state UNKNOWN, not "off"
    VID_HDR_PROBE_NO_OUTPUT_MATCH = 4,  // no DXGI output matched the window rect
} vid_hdr_probe_status_t;

typedef struct {
    vid_hdr_probe_status_t status;
    bool     windows_hdr_enabled;       // live output ColorSpace == RGB_FULL_G2084_NONE_P2020
    bool     advanced_color_valid;      // DisplayConfig Advanced Color query succeeded
    bool     advanced_color_supported;  // monitor/output supports Advanced Color/HDR
    bool     advanced_color_enabled;    // Windows Advanced Color/HDR setting is on
    bool     advanced_color_force_disabled;
    unsigned bits_per_color;            // DXGI_OUTPUT_DESC1.BitsPerColor
    unsigned color_space;               // raw DXGI_COLOR_SPACE_TYPE value
    char     color_space_name[48];      // decoded name or hex
    char     device_name[32];           // output device name (narrowed)
    /* Stable DisplayConfig identity captured with the output.  A live HDR
     * transition uses this exact adapter/source/target tuple after the old
     * window has been retired; it never re-selects another output midway. */
    bool     displayconfig_identity_valid;
    int32_t  displayconfig_adapter_high;
    uint32_t displayconfig_adapter_low;
    uint32_t displayconfig_source_id;
    uint32_t displayconfig_target_id;
    float    min_luminance;             // nits
    float    max_luminance;             // nits
    float    max_full_frame_luminance;  // nits

    /* Q2PRO-X 1.4 HDR-6C(b) — Windows SDR-reference-white for the matched
     * output (DisplayConfig GET_SDR_WHITE_LEVEL).  DWM composes the ANGLE
     * FP16 swapchain with SDR-content semantics on the observed path, i.e.
     * live presentation = app value * sdr_white_scale; gl_hdr_info
     * discloses it and screenshotjxr matches it (Codex HDR-6C binding,
     * MD/reports/2026-06/report_chatgpt_2026-06-10_hdr6c_jxr_sdrwhite_review_response.md).
     * raw = DISPLAYCONFIG_SDR_WHITE_LEVEL.SDRWhiteLevel: 1000 = 80 nits. */
    bool     sdr_white_valid;
    unsigned sdr_white_raw;
    float    sdr_white_nits;            // raw / 1000 * 80
    float    sdr_white_scale;           // raw / 1000
} vid_hdr_output_info_t;

#define VID_HDR_WINDOWS_HDR_SETTING_ENABLED(info_) \
    ((info_)->advanced_color_valid ? (info_)->advanced_color_enabled : (info_)->windows_hdr_enabled)

extern cvar_t       *vid_geometry;
extern cvar_t       *vid_modelist;
extern cvar_t       *vid_fullscreen;
extern cvar_t       *_vid_fullscreen;

extern const vid_driver_t   *vid;

bool VID_GetFullscreen(vrect_t *rc, int *freq_p, int *depth_p);
bool VID_GetGeometry(vrect_t *rc);
void VID_SetGeometry(const vrect_t *rc);
void VID_RequestModeChange(void);
void VID_ToggleFullscreen(void);
