/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#include "client.h"
#include "client/esports.h"

#include <GL/gl.h>
#include <GL/wglext.h>

static struct {
    HGLRC       context;        // handle to GL rendering context
    HMODULE     handle;         // handle to GL library
    unsigned    extensions;
    PFNWGLCREATECONTEXTATTRIBSARBPROC   CreateContextAttribsARB;
    PFNWGLCHOOSEPIXELFORMATARBPROC      ChoosePixelFormatARB;
    PFNWGLGETPIXELFORMATATTRIBIVARBPROC GetPixelFormatAttribivARB;
    PFNWGLSWAPINTERVALEXTPROC           SwapIntervalEXT;
    vid_hdr_float_config_info_t          hdr_float;
} wgl;

static cvar_t   *gl_allow_software;
static HANDLE    wgl_menu_idle_trace_file;
static unsigned  wgl_menu_idle_trace_start_ms;
static unsigned  wgl_menu_idle_trace_frame;
static int       wgl_effective_swap_interval = -9999;

enum {
    QWGL_ARB_create_context             = BIT(0),
    QWGL_ARB_multisample                = BIT(1),
    QWGL_ARB_pixel_format               = BIT(2),
    QWGL_EXT_create_context_es_profile  = BIT(3),
    QWGL_EXT_swap_control               = BIT(4),
    QWGL_EXT_swap_control_tear          = BIT(5),
    QWGL_ARB_pixel_format_float         = BIT(6),
    QWGL_EXT_colorspace                 = BIT(7),
};

static unsigned wgl_parse_extension_string(const char *s)
{
    static const char *const extnames[] = {
        "WGL_ARB_create_context",
        "WGL_ARB_multisample",
        "WGL_ARB_pixel_format",
        "WGL_EXT_create_context_es_profile",
        "WGL_EXT_swap_control",
        "WGL_EXT_swap_control_tear",
        "WGL_ARB_pixel_format_float",
        "WGL_EXT_colorspace",
        NULL
    };

    return Com_ParseExtensionString(s, extnames);
}

static void wgl_shutdown(void)
{
    if (wgl_menu_idle_trace_file) {
        const char end[] = "# trace end\n";
        DWORD written;
        WriteFile(wgl_menu_idle_trace_file, end, sizeof(end) - 1, &written, NULL);
        FlushFileBuffers(wgl_menu_idle_trace_file);
        CloseHandle(wgl_menu_idle_trace_file);
        wgl_menu_idle_trace_file = NULL;
    }

    wglMakeCurrent(NULL, NULL);

    if (wgl.context) {
        wglDeleteContext(wgl.context);
        wgl.context = NULL;
    }

    Win_Shutdown();

    memset(&wgl, 0, sizeof(wgl));
}

static void print_error(const char *what)
{
    Com_EPrintf("%s failed: %s\n", what, Sys_ErrorString(GetLastError()));
}

#define FAIL_OK     0
#define FAIL_SOFT   -1
#define FAIL_HARD   -2
#define FAIL_DEEP_COLOR -3

typedef struct {
    bool known;
    bool is_float;
    int  pixel_type;
    bool draw_to_window;
    bool support_opengl;
    bool double_buffer;
    int  acceleration;
    int  r, g, b, a;
    int  depth, stencil, samples;
    bool colorspace_known;
    int  colorspace;
} wgl_pf_info_t;

static bool wgl_read_pixel_format_attrs(HDC dc, int pixelformat, wgl_pf_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!wgl.GetPixelFormatAttribivARB)
        return false;

    const int attrs[] = {
        WGL_PIXEL_TYPE_ARB,
        WGL_DRAW_TO_WINDOW_ARB,
        WGL_SUPPORT_OPENGL_ARB,
        WGL_DOUBLE_BUFFER_ARB,
        WGL_ACCELERATION_ARB,
        WGL_RED_BITS_ARB,
        WGL_GREEN_BITS_ARB,
        WGL_BLUE_BITS_ARB,
        WGL_ALPHA_BITS_ARB,
        WGL_DEPTH_BITS_ARB,
        WGL_STENCIL_BITS_ARB,
        WGL_SAMPLE_BUFFERS_ARB,
        WGL_SAMPLES_ARB,
    };
    int vals[q_countof(attrs)] = { 0 };

    if (!wgl.GetPixelFormatAttribivARB(dc, pixelformat, 0,
                                       q_countof(attrs), attrs, vals))
        return false;

    out->known = true;
    out->pixel_type = vals[0];
    out->is_float = vals[0] == WGL_TYPE_RGBA_FLOAT_ARB;
    out->draw_to_window = vals[1] != 0;
    out->support_opengl = vals[2] != 0;
    out->double_buffer = vals[3] != 0;
    out->acceleration = vals[4];
    out->r = vals[5];
    out->g = vals[6];
    out->b = vals[7];
    out->a = vals[8];
    out->depth = vals[9];
    out->stencil = vals[10];
    out->samples = vals[11] ? vals[12] : 0;

    if (wgl.extensions & QWGL_EXT_colorspace) {
        const int cs_attr = WGL_COLORSPACE_EXT;
        int cs_val = 0;
        if (wgl.GetPixelFormatAttribivARB(dc, pixelformat, 0, 1, &cs_attr, &cs_val)) {
            out->colorspace_known = true;
            out->colorspace = cs_val;
        }
    }
    return true;
}

static void wgl_copy_current_attrs(const wgl_pf_info_t *pf)
{
    wgl.hdr_float.current_config_known = pf->known;
    wgl.hdr_float.current_config_float = pf->is_float;
    wgl.hdr_float.current_r = pf->r;
    wgl.hdr_float.current_g = pf->g;
    wgl.hdr_float.current_b = pf->b;
    wgl.hdr_float.current_a = pf->a;
    wgl.hdr_float.current_depth = pf->depth;
    wgl.hdr_float.current_stencil = pf->stencil;
    wgl.hdr_float.current_samples = pf->samples;
    wgl.hdr_float.current_colorspace_known = pf->colorspace_known;
    wgl.hdr_float.current_colorspace = pf->colorspace;
}

static bool wgl_float_pf_shape_ok(const wgl_pf_info_t *pf, r_opengl_config_t cfg)
{
    return pf->known
        && pf->is_float
        && pf->r >= 16 && pf->g >= 16 && pf->b >= 16 && pf->a >= 16
        && pf->depth >= cfg.depthbits
        && pf->stencil == cfg.stencilbits
        && pf->samples == cfg.multisamples;
}

static void wgl_probe_float_formats(HDC dc)
{
    wgl.hdr_float.ext_pixel_format_float =
        (wgl.extensions & QWGL_ARB_pixel_format_float) != 0
        && wgl.ChoosePixelFormatARB != NULL
        && wgl.GetPixelFormatAttribivARB != NULL;
    wgl.hdr_float.ext_colorspace =
        (wgl.extensions & QWGL_EXT_colorspace) != 0
        && wgl.ChoosePixelFormatARB != NULL
        && wgl.GetPixelFormatAttribivARB != NULL;
    if (!wgl.hdr_float.ext_pixel_format_float)
        return;

    const int attr[] = {
        WGL_DRAW_TO_WINDOW_ARB, TRUE,
        WGL_SUPPORT_OPENGL_ARB, TRUE,
        WGL_DOUBLE_BUFFER_ARB, TRUE,
        WGL_PIXEL_TYPE_ARB, WGL_TYPE_RGBA_FLOAT_ARB,
        0
    };
    int formats[512];
    UINT num_formats = 0;
    if (!wgl.ChoosePixelFormatARB(dc, attr, NULL, q_countof(formats), formats, &num_formats))
        return;

    wgl.hdr_float.float_window_configs = (int)num_formats;
    for (UINT i = 0; i < num_formats; i++) {
        wgl_pf_info_t pf;
        if (!wgl_read_pixel_format_attrs(dc, formats[i], &pf) || !pf.is_float)
            continue;
        if (!wgl.hdr_float.have_best
         || (pf.r >= 16 && pf.g >= 16 && pf.b >= 16 && pf.a >= 16)) {
            wgl.hdr_float.have_best = true;
            wgl.hdr_float.best_r = pf.r;
            wgl.hdr_float.best_g = pf.g;
            wgl.hdr_float.best_b = pf.b;
            wgl.hdr_float.best_a = pf.a;
            wgl.hdr_float.best_depth = pf.depth;
            wgl.hdr_float.best_stencil = pf.stencil;
            wgl.hdr_float.best_samples = pf.samples;
            if (pf.r >= 16 && pf.g >= 16 && pf.b >= 16 && pf.a >= 16)
                break;
        }
    }
}

static void wgl_probe_matching_fp16_format(HDC dc)
{
    if (!wgl.hdr_float.ext_pixel_format_float || !wgl.hdr_float.current_config_known)
        return;

    int attr[40];
    int n = 0;
    attr[n++] = WGL_DRAW_TO_WINDOW_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_SUPPORT_OPENGL_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_DOUBLE_BUFFER_ARB;   attr[n++] = TRUE;
    attr[n++] = WGL_PIXEL_TYPE_ARB;      attr[n++] = WGL_TYPE_RGBA_FLOAT_ARB;
    attr[n++] = WGL_RED_BITS_ARB;        attr[n++] = 16;
    attr[n++] = WGL_GREEN_BITS_ARB;      attr[n++] = 16;
    attr[n++] = WGL_BLUE_BITS_ARB;       attr[n++] = 16;
    attr[n++] = WGL_ALPHA_BITS_ARB;      attr[n++] = 16;
    attr[n++] = WGL_DEPTH_BITS_ARB;      attr[n++] = wgl.hdr_float.current_depth;
    attr[n++] = WGL_STENCIL_BITS_ARB;    attr[n++] = wgl.hdr_float.current_stencil;
    attr[n++] = WGL_SAMPLE_BUFFERS_ARB;  attr[n++] = wgl.hdr_float.current_samples > 0;
    attr[n++] = WGL_SAMPLES_ARB;         attr[n++] = wgl.hdr_float.current_samples;
    if (wgl.hdr_float.ext_colorspace) {
        attr[n++] = WGL_COLORSPACE_EXT;  attr[n++] = WGL_COLORSPACE_LINEAR_EXT;
    }
    attr[n] = 0;

    int formats[256];
    UINT num_formats = 0;
    if (!wgl.ChoosePixelFormatARB(dc, attr, NULL, q_countof(formats), formats, &num_formats))
        return;

    wgl.hdr_float.matching_fp16_configs = (int)num_formats;
    for (UINT i = 0; i < num_formats; i++) {
        wgl_pf_info_t pf;
        if (!wgl_read_pixel_format_attrs(dc, formats[i], &pf))
            continue;
        r_opengl_config_t cfg = {
            .depthbits = wgl.hdr_float.current_depth,
            .stencilbits = wgl.hdr_float.current_stencil,
            .multisamples = wgl.hdr_float.current_samples,
        };
        if (!wgl_float_pf_shape_ok(&pf, cfg))
            continue;
        wgl.hdr_float.have_matching = true;
        wgl.hdr_float.matching_r = pf.r;
        wgl.hdr_float.matching_g = pf.g;
        wgl.hdr_float.matching_b = pf.b;
        wgl.hdr_float.matching_a = pf.a;
        wgl.hdr_float.matching_depth = pf.depth;
        wgl.hdr_float.matching_stencil = pf.stencil;
        wgl.hdr_float.matching_samples = pf.samples;
        break;
    }
}

static bool wgl_choose_pixel_format_fp16(HDC dc, r_opengl_config_t cfg, int *out_format)
{
    if (!wgl.hdr_float.ext_pixel_format_float)
        return false;

    int attr[40];
    int n = 0;
    attr[n++] = WGL_DRAW_TO_WINDOW_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_SUPPORT_OPENGL_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_DOUBLE_BUFFER_ARB;   attr[n++] = TRUE;
    attr[n++] = WGL_PIXEL_TYPE_ARB;      attr[n++] = WGL_TYPE_RGBA_FLOAT_ARB;
    attr[n++] = WGL_RED_BITS_ARB;        attr[n++] = 16;
    attr[n++] = WGL_GREEN_BITS_ARB;      attr[n++] = 16;
    attr[n++] = WGL_BLUE_BITS_ARB;       attr[n++] = 16;
    attr[n++] = WGL_ALPHA_BITS_ARB;      attr[n++] = 16;
    attr[n++] = WGL_DEPTH_BITS_ARB;      attr[n++] = cfg.depthbits;
    attr[n++] = WGL_STENCIL_BITS_ARB;    attr[n++] = cfg.stencilbits;
    attr[n++] = WGL_SAMPLE_BUFFERS_ARB;  attr[n++] = cfg.multisamples > 0;
    attr[n++] = WGL_SAMPLES_ARB;         attr[n++] = cfg.multisamples;
    if (wgl.hdr_float.ext_colorspace) {
        attr[n++] = WGL_COLORSPACE_EXT;  attr[n++] = WGL_COLORSPACE_LINEAR_EXT;
    }
    attr[n] = 0;

    int formats[256];
    UINT num_formats = 0;
    if (!wgl.ChoosePixelFormatARB(dc, attr, NULL, q_countof(formats), formats, &num_formats)
     || num_formats == 0) {
        Com_DPrintf("WGL HDR: no FP16 pixel format for depth %d stencil %d samples %d\n",
                    cfg.depthbits, cfg.stencilbits, cfg.multisamples);
        return false;
    }

    for (UINT i = 0; i < num_formats; i++) {
        wgl_pf_info_t pf;
        if (!wgl_read_pixel_format_attrs(dc, formats[i], &pf))
            continue;
        if (!wgl_float_pf_shape_ok(&pf, cfg))
            continue;
        if (wgl.hdr_float.ext_colorspace
         && pf.colorspace_known
         && pf.colorspace != WGL_COLORSPACE_LINEAR_EXT)
            continue;
        *out_format = formats[i];
        return true;
    }

    Com_DPrintf("WGL HDR: FP16 pixel formats found, none preserve d%d s%d ms%d\n",
                cfg.depthbits, cfg.stencilbits, cfg.multisamples);
    return false;
}

static bool wgl_choose_pixel_format_rgba(HDC dc, r_opengl_config_t cfg, int *out_format)
{
    if (!wgl.ChoosePixelFormatARB)
        return false;

    int attr[32];
    int n = 0;
    attr[n++] = WGL_DRAW_TO_WINDOW_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_SUPPORT_OPENGL_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_DOUBLE_BUFFER_ARB;   attr[n++] = TRUE;
    attr[n++] = WGL_PIXEL_TYPE_ARB;      attr[n++] = WGL_TYPE_RGBA_ARB;
    attr[n++] = WGL_COLOR_BITS_ARB;      attr[n++] = cfg.colorbits;
    attr[n++] = WGL_DEPTH_BITS_ARB;      attr[n++] = cfg.depthbits;
    attr[n++] = WGL_STENCIL_BITS_ARB;    attr[n++] = cfg.stencilbits;
    attr[n++] = WGL_SAMPLE_BUFFERS_ARB;  attr[n++] = cfg.multisamples > 0;
    attr[n++] = WGL_SAMPLES_ARB;         attr[n++] = cfg.multisamples;
    attr[n] = 0;

    int formats[256];
    UINT num_formats = 0;
    if (!wgl.ChoosePixelFormatARB(dc, attr, NULL, q_countof(formats),
                                  formats, &num_formats)
     || num_formats == 0)
        return false;

    for (UINT i = 0; i < num_formats; i++) {
        wgl_pf_info_t pf;
        if (!wgl_read_pixel_format_attrs(dc, formats[i], &pf))
            continue;
        if (pf.depth < cfg.depthbits || pf.stencil < cfg.stencilbits)
            continue;
        if (cfg.multisamples > 0 && pf.samples < cfg.multisamples)
            continue;
        *out_format = formats[i];
        return true;
    }

    return false;
}

static bool wgl_rgb10a2_shape_ok(const wgl_pf_info_t *pf,
                                 r_opengl_config_t cfg, int samples)
{
    return pf->known
        && pf->pixel_type == WGL_TYPE_RGBA_ARB
        && !pf->is_float
        && pf->draw_to_window
        && pf->support_opengl
        && pf->double_buffer
        && pf->acceleration == WGL_FULL_ACCELERATION_ARB
        && pf->r == 10 && pf->g == 10 && pf->b == 10 && pf->a == 2
        && pf->depth >= cfg.depthbits
        && pf->stencil >= cfg.stencilbits
        && pf->samples == samples;
}

static bool wgl_choose_pixel_format_rgb10a2(HDC dc, r_opengl_config_t cfg,
                                             int samples, int *out_format)
{
    if (!wgl.ChoosePixelFormatARB || !wgl.GetPixelFormatAttribivARB)
        return false;

    int attr[40];
    int n = 0;
    attr[n++] = WGL_DRAW_TO_WINDOW_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_SUPPORT_OPENGL_ARB;  attr[n++] = TRUE;
    attr[n++] = WGL_DOUBLE_BUFFER_ARB;   attr[n++] = TRUE;
    attr[n++] = WGL_ACCELERATION_ARB;    attr[n++] = WGL_FULL_ACCELERATION_ARB;
    attr[n++] = WGL_PIXEL_TYPE_ARB;      attr[n++] = WGL_TYPE_RGBA_ARB;
    attr[n++] = WGL_RED_BITS_ARB;        attr[n++] = 10;
    attr[n++] = WGL_GREEN_BITS_ARB;      attr[n++] = 10;
    attr[n++] = WGL_BLUE_BITS_ARB;       attr[n++] = 10;
    attr[n++] = WGL_ALPHA_BITS_ARB;      attr[n++] = 2;
    attr[n++] = WGL_DEPTH_BITS_ARB;      attr[n++] = cfg.depthbits;
    attr[n++] = WGL_STENCIL_BITS_ARB;    attr[n++] = cfg.stencilbits;
    attr[n++] = WGL_SAMPLE_BUFFERS_ARB;  attr[n++] = samples > 0;
    attr[n++] = WGL_SAMPLES_ARB;         attr[n++] = samples;
    attr[n] = 0;

    int formats[256];
    UINT num_formats = 0;
    if (!wgl.ChoosePixelFormatARB(dc, attr, NULL, q_countof(formats),
                                  formats, &num_formats))
        return false;

    for (UINT i = 0; i < num_formats; i++) {
        wgl_pf_info_t pf;
        if (!wgl_read_pixel_format_attrs(dc, formats[i], &pf))
            continue;
        if (!wgl_rgb10a2_shape_ok(&pf, cfg, samples))
            continue;
        *out_format = formats[i];
        return true;
    }

    return false;
}

static bool wgl_choose_rgb10a2_with_msaa_fallback(HDC dc,
                                                   r_opengl_config_t cfg,
                                                   int *out_format,
                                                   int *got_samples)
{
    static const int ladder[] = { 32, 16, 8, 4, 2 };
    int want = cfg.multisamples;

    if (want > 0 && wgl_choose_pixel_format_rgb10a2(dc, cfg, want, out_format)) {
        *got_samples = want;
        return true;
    }

    for (int i = 0; i < q_countof(ladder); i++) {
        int samples = ladder[i];
        if (samples >= want)
            continue;
        if (wgl_choose_pixel_format_rgb10a2(dc, cfg, samples, out_format)) {
            *got_samples = samples;
            return true;
        }
    }

    if (wgl_choose_pixel_format_rgb10a2(dc, cfg, 0, out_format)) {
        *got_samples = 0;
        return true;
    }

    return false;
}

/* Q2PRO-X Bugs/74 2026-06-29 — graceful MSAA downgrade for native WGL.  Try the
 * requested sample count, then step DOWN the standard ladder, taking the best
 * supported RGBA format that still meets the requested colour/depth/stencil.
 * Returns the obtained sample count in *got_samples.  The 0-sample case is left
 * to the robust DescribePixelFormat scan in wgl_setup_gl (some NVIDIA drivers
 * rank stencil-0 formats first under ChoosePixelFormatARB). */
static bool wgl_choose_pixel_format_rgba_downgrade(HDC dc, r_opengl_config_t cfg,
                                                   int *out_format, int *got_samples)
{
    static const int ladder[] = { 32, 16, 8, 4, 2 };
    int want = cfg.multisamples;
    for (int i = 0; i < q_countof(ladder); i++) {
        int s = ladder[i];
        if (s > want)
            continue;
        r_opengl_config_t try_cfg = cfg;
        try_cfg.multisamples = s;
        int fmt = 0;
        if (wgl_choose_pixel_format_rgba(dc, try_cfg, &fmt) && fmt) {
            *out_format = fmt;
            *got_samples = s;
            return true;
        }
    }
    return false;
}

static int wgl_setup_gl(r_opengl_config_t cfg)
{
    PIXELFORMATDESCRIPTOR pfd;
    int pixelformat;
    bool rgb10a2_candidate_selected = false;

    // create the main window
    Win_Init();
    CL_WglHdrTransition_CaptureOutputBaseline();

    // choose pixel format
    pixelformat = 0;
    memset(&wgl.hdr_float, 0, sizeof(wgl.hdr_float));
    wgl.hdr_float.fp16_fail_reason = VID_FP16_NOT_ATTEMPTED;
    wgl.hdr_float.sdr_colorbits_requested = cfg.colorbits_requested;
    wgl.hdr_float.sdr_colorbits_auto = cfg.colorbits_auto;
    wgl.hdr_float.sdr_requested_samples = cfg.multisamples;
    {
        win_pending_output_info_t pending;
        win_get_pending_output_info(&pending);
        wgl.hdr_float.sdr_target_known = pending.output.status == VID_HDR_PROBE_OK;
        wgl.hdr_float.sdr_target_bits_per_color = pending.output.bits_per_color;
        wgl.hdr_float.sdr_target_primary_fallback = pending.used_primary_fallback;
        Q_strlcpy(wgl.hdr_float.sdr_target_device, pending.output.device_name,
                  sizeof(wgl.hdr_float.sdr_target_device));
        Q_strlcpy(wgl.hdr_float.sdr_target_selection, pending.selection,
                  sizeof(wgl.hdr_float.sdr_target_selection));
    }
    wgl.hdr_float.sdr_rgb10a2_wanted = cfg.colorbits_requested == 30
        || (cfg.colorbits_auto
            && wgl.hdr_float.sdr_target_known
            && wgl.hdr_float.sdr_target_bits_per_color >= 10);
    wgl_probe_float_formats(win.dc);

    /* Q2PRO-X 1.4 GW1 — true-HDR output for native win32wgl.  The EGL path
     * selects an FP16 window surface through EGL_EXT_pixel_format_float; the
     * equivalent WGL route is WGL_ARB_pixel_format_float +
     * WGL_TYPE_RGBA_FLOAT_ARB.  Keep the same gates as EGL: internal HDR on,
     * HDR output requested, Windows HDR active, and a depth/stencil/MSAA shape
     * that preserves the AVFX sky-stencil invariant.  Native WGL additionally
     * defers FP16 while no world/demo is active: Windows HDR + WGL FP16 in the
     * mapless 2D menu can wedge the desktop, while active maps are stable. */
    if (Cvar_VariableInteger("gl_hdr") > 0 && Cvar_VariableInteger("gl_hdr_output") > 0) {
        vid_hdr_output_info_t hi;
        if (!CL_WglTrueHDRSurfaceWantedNow()) {
            wgl.hdr_float.fp16_fail_reason = VID_FP16_DEFERRED_NO_MAP;
        } else {
            win_get_dxgi_hdr_info(&hi);
            bool windows_hdr_ok = VID_HDR_WINDOWS_HDR_SETTING_ENABLED(&hi);
            if (hi.status != VID_HDR_PROBE_OK) {
                wgl.hdr_float.fp16_fail_reason = VID_FP16_DISPLAY_NOT_HDR;
            } else if (!windows_hdr_ok) {
                wgl.hdr_float.fp16_fail_reason = VID_FP16_WINDOWS_HDR_OFF;
            } else if (CL_WglHdrTransition_ForceFp16Failure()) {
                wgl.hdr_float.fp16_fail_reason = VID_FP16_NO_FP16_SURFACE;
                Com_Printf("WGL true-HDR FP16 selection forced to fail by "
                           "vid_hdr_transition_fault=2.\n");
            } else if (!wgl.hdr_float.ext_pixel_format_float) {
                wgl.hdr_float.fp16_fail_reason = VID_FP16_NO_FLOAT_EXT;
            } else if (wgl_choose_pixel_format_fp16(win.dc, cfg, &pixelformat)) {
                wgl.hdr_float.fp16_selected = true;
                wgl.hdr_float.fp16_fail_reason = VID_FP16_OK;
                Com_Printf("WGL true-HDR FP16 pixel format selected (scRGB output).\n");
            } else {
                /* Retry FP16 on the same failsafe shape the accepted fixed ladder
                 * uses when the requested format is unavailable: D24S8, no MSAA.
                 * This keeps true HDR available on drivers that expose FP16 window
                 * formats only for the common non-MSAA shape. */
                r_opengl_config_t fp16_failsafe = cfg;
                fp16_failsafe.depthbits = 24;
                fp16_failsafe.stencilbits = 8;
                fp16_failsafe.multisamples = 0;
                if ((cfg.depthbits != fp16_failsafe.depthbits
                  || cfg.stencilbits != fp16_failsafe.stencilbits
                  || cfg.multisamples != fp16_failsafe.multisamples)
                 && wgl_choose_pixel_format_fp16(win.dc, fp16_failsafe, &pixelformat)) {
                    wgl.hdr_float.fp16_selected = true;
                    wgl.hdr_float.fp16_fail_reason = VID_FP16_OK;
                    Com_Printf("WGL true-HDR FP16 using failsafe shape (24-bit depth + 8-bit stencil, no MSAA).\n");
                }
                if (!pixelformat)
                    wgl.hdr_float.fp16_fail_reason = VID_FP16_NO_FP16_SURFACE;
            }
            if (!wgl.hdr_float.fp16_selected) {
                Com_Printf("WGL true-HDR FP16 not selected: reason=%d status=%d live_hdr=%d adv=%d/%d/%d/%d ext=%d configs=%d\n",
                           wgl.hdr_float.fp16_fail_reason,
                           hi.status,
                           hi.windows_hdr_enabled ? 1 : 0,
                           hi.advanced_color_valid ? 1 : 0,
                           hi.advanced_color_supported ? 1 : 0,
                           hi.advanced_color_enabled ? 1 : 0,
                           hi.advanced_color_force_disabled ? 1 : 0,
                           wgl.hdr_float.ext_pixel_format_float ? 1 : 0,
                           wgl.hdr_float.float_window_configs);
            }
        }
    }

    if (pixelformat) {
        wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_TRUE_HDR_FP16;
    } else if (wgl.hdr_float.sdr_rgb10a2_wanted) {
        int got_samples = cfg.multisamples;
        if (wgl_choose_rgb10a2_with_msaa_fallback(win.dc, cfg,
                                                   &pixelformat, &got_samples)) {
            rgb10a2_candidate_selected = true;
            wgl.hdr_float.sdr_rgb10a2_selected = true;
            wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_RGB10A2_SELECTED;
            if (got_samples != cfg.multisamples)
                Com_Printf("WGL RGB10A2: MSAA %dx unavailable; using %dx to preserve 10-bit color.\n",
                           cfg.multisamples, got_samples);
            cfg.multisamples = got_samples;
        } else {
            wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_RGB10A2_UNAVAILABLE;
            Com_WPrintf("WGL RGB10A2 unavailable for D%d/S%d; falling back to ordinary RGB8-class selection.\n",
                        cfg.depthbits, cfg.stencilbits);
            cfg.colorbits = 24;
        }
    } else if (cfg.colorbits_auto && !wgl.hdr_float.sdr_target_known) {
        wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_TARGET_UNKNOWN;
        cfg.colorbits = 24;
    } else {
        wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_RGB8_POLICY;
    }

    /* Prefer ARB pixel-format selection for the regular SDR path as well.
     * The legacy GDI chooser can silently return stencil-0 formats on WGL,
     * which breaks AVFX stencil-backed puddle/model-reflection/stars passes.
     *
     * Q2PRO-X Bugs/74 2026-06-29 — when the requested MSAA sample count has no
     * pixel format (e.g. gl_multisamples 32 on this NVIDIA driver) step DOWN the
     * sample ladder and take the best supported count instead of dropping the
     * whole HDR/depth/stencil render path into the global failsafe config.  If
     * even the lowest MSAA is unavailable, disable MSAA and fall through to the
     * robust DescribePixelFormat stencil scan below — still NOT the failsafe. */
    if (!pixelformat && cfg.multisamples > 0) {
        int got_samples = cfg.multisamples;
        if (wgl_choose_pixel_format_rgba_downgrade(win.dc, cfg, &pixelformat, &got_samples)) {
            if (got_samples != cfg.multisamples)
                Com_Printf("WGL MSAA %dx unavailable; using %dx.\n",
                           cfg.multisamples, got_samples);
            cfg.multisamples = got_samples;
        } else {
            Com_Printf("WGL MSAA %dx unavailable; disabling MSAA.\n", cfg.multisamples);
            cfg.multisamples = 0;
        }
    } else if (!pixelformat) {
        wgl_choose_pixel_format_rgba(win.dc, cfg, &pixelformat);
    }

    /* MSAA needs wglChoosePixelFormatARB (the sample count is not in the
     * PIXELFORMATDESCRIPTOR).  Request it, then pick a returned format that
     * actually meets the stencil request — some NVIDIA drivers rank a
     * stencil-0 format first even though WGL_STENCIL_BITS_ARB asked for 8
     * (it is honored as a loose preference, not a hard filter). */
    if (!pixelformat && cfg.multisamples && wgl.ChoosePixelFormatARB) {
        int attr[24];
        int n = 0;
        attr[n++] = WGL_DRAW_TO_WINDOW_ARB;  attr[n++] = TRUE;
        attr[n++] = WGL_SUPPORT_OPENGL_ARB;  attr[n++] = TRUE;
        attr[n++] = WGL_DOUBLE_BUFFER_ARB;   attr[n++] = TRUE;
        attr[n++] = WGL_PIXEL_TYPE_ARB;      attr[n++] = WGL_TYPE_RGBA_ARB;
        attr[n++] = WGL_COLOR_BITS_ARB;      attr[n++] = cfg.colorbits;
        attr[n++] = WGL_DEPTH_BITS_ARB;      attr[n++] = cfg.depthbits;
        attr[n++] = WGL_STENCIL_BITS_ARB;    attr[n++] = cfg.stencilbits;
        attr[n++] = WGL_SAMPLE_BUFFERS_ARB;  attr[n++] = 1;
        attr[n++] = WGL_SAMPLES_ARB;         attr[n++] = cfg.multisamples;
        attr[n] = 0;

        int  formats[256];
        UINT num_formats = 0;

        if (!wgl.ChoosePixelFormatARB(win.dc, attr, NULL, 256, formats, &num_formats) || num_formats == 0) {
            Com_EPrintf("No suitable OpenGL pixelformat found for %d multisamples\n", cfg.multisamples);
            goto soft;
        }
        pixelformat = formats[0];
        if (cfg.stencilbits > 0) {
            for (UINT i = 0; i < num_formats; i++) {
                PIXELFORMATDESCRIPTOR tpfd;
                if (DescribePixelFormat(win.dc, formats[i], sizeof(tpfd), &tpfd)
                    && tpfd.cStencilBits >= cfg.stencilbits
                    && tpfd.cDepthBits   >= cfg.depthbits) {
                    pixelformat = formats[i];
                    break;
                }
            }
        }
    }

    /* No MSAA (or no ARB): enumerate every pixel format on the DC and pick
     * the first hardware double-buffered RGBA format that meets color / depth
     * / STENCIL.  Both the GDI ChoosePixelFormat and wglChoosePixelFormatARB
     * rank stencil-0 formats first on some drivers and silently drop the
     * stencil buffer the AVFX sky-stencil passes (dedicated point-stars,
     * celestial meteors, comets) require — so we select explicitly. */
    if (!pixelformat) {
        int total = DescribePixelFormat(win.dc, 1, 0, NULL);
        for (int i = 1; i <= total; i++) {
            PIXELFORMATDESCRIPTOR t;
            if (!DescribePixelFormat(win.dc, i, sizeof(t), &t))
                continue;
            unsigned need = PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER | PFD_DRAW_TO_WINDOW;
            if ((t.dwFlags & need) != need)
                continue;
            if ((t.dwFlags & PFD_GENERIC_FORMAT) && !gl_allow_software->integer)
                continue;
            if (t.iPixelType != PFD_TYPE_RGBA)
                continue;
            if (t.cColorBits < cfg.colorbits || t.cDepthBits < cfg.depthbits
                || t.cStencilBits < cfg.stencilbits)
                continue;
            pixelformat = i;
            break;
        }
    }

    /* Last resort: let GDI choose (may drop stencil, but better than aborting
     * the whole backend — the explicit scan above already failed). */
    if (!pixelformat) {
        pfd = (PIXELFORMATDESCRIPTOR) {
            .nSize = sizeof(pfd),
            .nVersion = 1,
            .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
            .iPixelType = PFD_TYPE_RGBA,
            .cColorBits = cfg.colorbits,
            .cDepthBits = cfg.depthbits,
            .cStencilBits = cfg.stencilbits,
            .iLayerType = PFD_MAIN_PLANE,
        };

        if (!(pixelformat = ChoosePixelFormat(win.dc, &pfd))) {
            print_error("ChoosePixelFormat");
            goto soft;
        }
    }

    // set pixel format
    if (!DescribePixelFormat(win.dc, pixelformat, sizeof(pfd), &pfd)) {
        print_error("DescribePixelFormat");
        goto soft;
    }


    if (!SetPixelFormat(win.dc, pixelformat, &pfd)) {
        print_error("SetPixelFormat");
        if (rgb10a2_candidate_selected) {
            CL_WglTrueHDRSurfaceRestartConsumed();
            Win_Shutdown();
            return FAIL_DEEP_COLOR;
        }
        goto soft;
    }

    {
        wgl_pf_info_t pf;
        if (wgl_read_pixel_format_attrs(win.dc, pixelformat, &pf)) {
            wgl_copy_current_attrs(&pf);
            wgl.hdr_float.sdr_pixel_format = pixelformat;
            wgl.hdr_float.sdr_selected_samples = pf.samples;
            if (rgb10a2_candidate_selected
             && !wgl_rgb10a2_shape_ok(&pf, cfg, cfg.multisamples)) {
                Com_WPrintf("WGL RGB10A2 post-SetPixelFormat verification failed: R%dG%dB%dA%d D%d/S%d MSAA%d.\n",
                            pf.r, pf.g, pf.b, pf.a, pf.depth, pf.stencil, pf.samples);
                wgl.hdr_float.sdr_rgb10a2_selected = false;
                wgl.hdr_float.sdr_fallback_reason = VID_WGL_SDR_RGB10A2_UNAVAILABLE;
            }
            wgl_probe_matching_fp16_format(win.dc);
            if (wgl.hdr_float.fp16_selected && !pf.is_float) {
                Com_WPrintf("WGL true-HDR requested but selected pixel format is not FLOAT - staying on SDR surface\n");
                wgl.hdr_float.fp16_selected = false;
                wgl.hdr_float.fp16_fail_reason = VID_FP16_NO_FP16_SURFACE;
            }
        }
    }

    if (wgl.hdr_float.current_config_known) {
        Com_Printf("WGL SDR precision: request=%s raw=%d target=%s/%u-bpc selection=%s%s surface=R%dG%dB%dA%d pf=%d result=%s\n",
                   cfg.colorbits_auto ? "auto" : "explicit",
                   cfg.colorbits_requested,
                   wgl.hdr_float.sdr_target_device[0]
                       ? wgl.hdr_float.sdr_target_device : "unknown",
                   wgl.hdr_float.sdr_target_bits_per_color,
                   wgl.hdr_float.sdr_target_selection,
                   wgl.hdr_float.sdr_target_primary_fallback ? "/fallback" : "",
                   wgl.hdr_float.current_r, wgl.hdr_float.current_g,
                   wgl.hdr_float.current_b, wgl.hdr_float.current_a,
                   pixelformat,
                   wgl.hdr_float.fp16_selected ? "true-hdr-fp16"
                       : wgl.hdr_float.sdr_rgb10a2_selected ? "rgb10a2"
                       : "ordinary");
    } else {
        Com_Printf("WGL SDR precision: request=%d target=%s/%u-bpc selection=%s surface=unknown pf=%d\n",
                   cfg.colorbits_requested,
                   wgl.hdr_float.sdr_target_device[0]
                       ? wgl.hdr_float.sdr_target_device : "unknown",
                   wgl.hdr_float.sdr_target_bits_per_color,
                   wgl.hdr_float.sdr_target_selection,
                   pixelformat);
    }

    // check for software emulation
    if (pfd.dwFlags & PFD_GENERIC_FORMAT) {
        if (!gl_allow_software->integer) {
            Com_EPrintf("No hardware OpenGL acceleration detected\n");
            goto soft;
        }
        Com_WPrintf("Using software emulation\n");
    } else if (pfd.dwFlags & PFD_GENERIC_ACCELERATED) {
        Com_DPrintf("MCD acceleration found\n");
    } else {
        Com_DPrintf("ICD acceleration found\n");
    }

    // startup the OpenGL subsystem by creating a context and making it current
    if (wgl.CreateContextAttribsARB && (cfg.debug || cfg.profile)) {
        int attr[9];
        int i = 0;

        if (cfg.profile) {
            attr[i++] = WGL_CONTEXT_MAJOR_VERSION_ARB;
            attr[i++] = cfg.major_ver;
            attr[i++] = WGL_CONTEXT_MINOR_VERSION_ARB;
            attr[i++] = cfg.minor_ver;
        }
        if (cfg.profile == QGL_PROFILE_ES) {
            attr[i++] = WGL_CONTEXT_PROFILE_MASK_ARB;
            attr[i++] = WGL_CONTEXT_ES_PROFILE_BIT_EXT;
        }
        if (cfg.debug) {
            attr[i++] = WGL_CONTEXT_FLAGS_ARB;
            attr[i++] = WGL_CONTEXT_DEBUG_BIT_ARB;
        }
        attr[i] = 0;

        if (!(wgl.context = wgl.CreateContextAttribsARB(win.dc, NULL, attr))) {
            print_error("wglCreateContextAttribsARB");
            goto soft;
        }
    } else {
        if (!(wgl.context = wglCreateContext(win.dc))) {
            print_error("wglCreateContext");
            goto hard;
        }
    }

    if (!wglMakeCurrent(win.dc, wgl.context)) {
        print_error("wglMakeCurrent");
        wglDeleteContext(wgl.context);
        wgl.context = NULL;
        goto hard;
    }

    CL_WglTrueHDRSurfaceRestartConsumed();
    return FAIL_OK;

soft:
    // it failed, clean up
    CL_WglTrueHDRSurfaceRestartConsumed();
    Win_Shutdown();
    return FAIL_SOFT;

hard:
    CL_WglTrueHDRSurfaceRestartConsumed();
    Win_Shutdown();
    return FAIL_HARD;
}

#define GPA(x)  (void *)wglGetProcAddress(x)

static unsigned get_fake_window_extensions(void)
{
    static const char class[] = "Q2PRO FAKE WINDOW CLASS";
    static const char name[] = "Q2PRO FAKE WINDOW NAME";
    unsigned extensions = 0;

    WNDCLASSEXA wc = {
        .cbSize = sizeof(wc),
        .lpfnWndProc = DefWindowProc,
        .hInstance = hGlobalInstance,
        .lpszClassName = class,
    };

    if (!RegisterClassExA(&wc))
        goto fail0;

    HWND wnd = CreateWindowA(class, name, 0, 0, 0, 0, 0,
                             NULL, NULL, hGlobalInstance, NULL);
    if (!wnd)
        goto fail1;

    HDC dc;
    if (!(dc = GetDC(wnd)))
        goto fail2;

    PIXELFORMATDESCRIPTOR pfd = {
        .nSize = sizeof(pfd),
        .nVersion = 1,
        .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
        .iPixelType = PFD_TYPE_RGBA,
        .cColorBits = 24,
        .cDepthBits = 24,
        .iLayerType = PFD_MAIN_PLANE,
    };

    int pixelformat;
    if (!(pixelformat = ChoosePixelFormat(dc, &pfd)))
        goto fail3;

    if (!SetPixelFormat(dc, pixelformat, &pfd))
        goto fail3;

    HGLRC rc;
    if (!(rc = wglCreateContext(dc)))
        goto fail3;

    if (!wglMakeCurrent(dc, rc))
        goto fail4;

    PFNWGLGETEXTENSIONSSTRINGARBPROC wglGetExtensionsStringARB = GPA("wglGetExtensionsStringARB");
    if (!wglGetExtensionsStringARB)
        goto fail5;

    extensions = wgl_parse_extension_string(wglGetExtensionsStringARB(dc));

    if (extensions & QWGL_ARB_create_context)
        wgl.CreateContextAttribsARB = GPA("wglCreateContextAttribsARB");

    if (extensions & QWGL_ARB_pixel_format)
        wgl.ChoosePixelFormatARB = GPA("wglChoosePixelFormatARB");
    if (extensions & QWGL_ARB_pixel_format)
        wgl.GetPixelFormatAttribivARB = GPA("wglGetPixelFormatAttribivARB");

fail5:
    wglMakeCurrent(NULL, NULL);
fail4:
    wglDeleteContext(rc);
fail3:
    ReleaseDC(wnd, dc);
fail2:
    DestroyWindow(wnd);
fail1:
    UnregisterClassA(class, hGlobalInstance);
fail0:
    return extensions;
}

static bool wgl_init(void)
{
    const char *extensions = NULL;
    unsigned fake_extensions = 0;
    r_opengl_config_t cfg;
    int ret;

    gl_allow_software = Cvar_Get("gl_allow_software", "0", 0);

    wgl.handle = GetModuleHandle("opengl32");
    if (!wgl.handle) {
        print_error("GetModuleHandle");
        return false;
    }

    cfg = R_GetGLConfig();

    // check for extensions by creating a fake window
    /* Always probe WGL extensions via a fake window so wglChoosePixelFormatARB
     * is available even without MSAA/profile/debug — it is the only reliable
     * way to obtain the requested stencil bits (the legacy GDI chooser drops
     * them, which breaks AVFX sky-stencil passes). */
    fake_extensions = get_fake_window_extensions();
    wgl.extensions = fake_extensions;

    if (cfg.multisamples) {
        if (fake_extensions & QWGL_ARB_multisample) {
            if (!wgl.ChoosePixelFormatARB) {
                Com_WPrintf("Ignoring WGL_ARB_multisample, WGL_ARB_pixel_format not found\n");
                cfg.multisamples = 0;
            }
        } else {
            Com_WPrintf("WGL_ARB_multisample not found for %d multisamples\n", cfg.multisamples);
            cfg.multisamples = 0;
        }
    }

    if ((cfg.debug || cfg.profile) && !wgl.CreateContextAttribsARB) {
        Com_WPrintf("WGL_ARB_create_context not found\n");
        cfg.debug = false;
        cfg.profile = QGL_PROFILE_NONE;
    }

    if (cfg.profile == QGL_PROFILE_ES && !(fake_extensions & QWGL_EXT_create_context_es_profile)) {
        Com_WPrintf("WGL_EXT_create_context_es_profile not found\n");
        cfg.profile = QGL_PROFILE_NONE;
    }

    // create window, choose PFD, setup OpenGL context
    ret = wgl_setup_gl(cfg);

    if (ret == FAIL_DEEP_COLOR) {
        Com_WPrintf("WGL RGB10A2 SetPixelFormat failed; recreating the window with the ordinary RGB8 path.\n");
        r_opengl_config_t ordinary = cfg;
        ordinary.colorbits = 24;
        ordinary.colorbits_requested = 24;
        ordinary.colorbits_auto = false;
        cfg = ordinary;
        ret = wgl_setup_gl(ordinary);
    }

    // attempt to recover
    if (ret == FAIL_SOFT) {
        Com_Printf("Falling back to failsafe config\n");
        /* Inherit the requested config — notably stencilbits (the AVFX sky-
         * stencil invariant) plus depth/profile/debug — and drop only MSAA,
         * which is the usual reason the primary attempt fails. The old
         * failsafe hardcoded color/depth only, so stencilbits defaulted to 0
         * and silently disabled every sky-stencil pass on win32wgl (no
         * point-stars / celestial meteors / comets). */
        r_opengl_config_t failsafe = cfg;
        failsafe.multisamples = 0;
        ret = wgl_setup_gl(failsafe);
    }

    if (ret) {
        // it failed, clean up
        memset(&wgl, 0, sizeof(wgl));
        return false;
    }

    // initialize WGL extensions
    PFNWGLGETEXTENSIONSSTRINGARBPROC wglGetExtensionsStringARB = GPA("wglGetExtensionsStringARB");
    if (wglGetExtensionsStringARB)
        extensions = wglGetExtensionsStringARB(win.dc);

    // fall back to GL_EXTENSIONS for legacy drivers
    if (!extensions || !*extensions)
        extensions = (const char *)glGetString(GL_EXTENSIONS);

    wgl.extensions = wgl_parse_extension_string(extensions);

    if (wgl.extensions & QWGL_EXT_swap_control)
        wgl.SwapIntervalEXT = GPA("wglSwapIntervalEXT");

    if (!wgl.SwapIntervalEXT)
        Com_WPrintf("WGL_EXT_swap_control not found\n");

    return true;
}

static void *wgl_get_proc_addr(const char *sym)
{
    void *entry = wglGetProcAddress(sym);

    if (entry)
        return entry;

    return GetProcAddress(wgl.handle, sym);
}

static void wgl_menu_idle_trace_(const char *stage)
{
    if (!Cvar_VariableInteger("r_wgl_menu_idle_trace"))
        return;

    if (!wgl.hdr_float.current_config_float || !CL_ShouldYieldMenuIdleSpin()) {
        if (wgl_menu_idle_trace_file) {
            char line[128];
            DWORD written;
            Q_snprintf(line, sizeof(line), "# trace stop stage=%s\n", stage);
            WriteFile(wgl_menu_idle_trace_file, line, strlen(line), &written, NULL);
            FlushFileBuffers(wgl_menu_idle_trace_file);
            CloseHandle(wgl_menu_idle_trace_file);
            wgl_menu_idle_trace_file = NULL;
        }
        return;
    }

    unsigned now = Sys_Milliseconds();
    if (!wgl_menu_idle_trace_start_ms)
        wgl_menu_idle_trace_start_ms = now ? now : 1;

    if (now - wgl_menu_idle_trace_start_ms > 60000)
        return;

    if (!wgl_menu_idle_trace_file) {
        char path[MAX_OSPATH];
        DWORD written;
        CreateDirectoryA("baseq2", NULL);
        CreateDirectoryA("baseq2\\q2pro-x", NULL);
        CreateDirectoryA("baseq2\\q2pro-x\\diag", NULL);
        Q_snprintf(path, sizeof(path),
                   "baseq2\\q2pro-x\\diag\\wgl_menu_idle_present_%u.log",
                   wgl_menu_idle_trace_start_ms);
        wgl_menu_idle_trace_file = CreateFileA(path, GENERIC_WRITE,
                                               FILE_SHARE_READ, NULL,
                                               CREATE_ALWAYS,
                                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (!wgl_menu_idle_trace_file || wgl_menu_idle_trace_file == INVALID_HANDLE_VALUE) {
            wgl_menu_idle_trace_file = NULL;
            return;
        }
        const char hdr[] =
            "# WGL no-map FP16 present trace\n"
            "# fields: ms frame stage\n";
        WriteFile(wgl_menu_idle_trace_file, hdr, sizeof(hdr) - 1, &written, NULL);
        FlushFileBuffers(wgl_menu_idle_trace_file);
    }

    char line[128];
    DWORD written;
    Q_snprintf(line, sizeof(line), "%u %u %s\n",
               now, wgl_menu_idle_trace_frame, stage);
    WriteFile(wgl_menu_idle_trace_file, line, strlen(line), &written, NULL);
    FlushFileBuffers(wgl_menu_idle_trace_file);

    if (!strcmp(stage, "after_swap"))
        wgl_menu_idle_trace_frame++;
}

static void wgl_apply_swap_interval_(int val)
{
    if (wgl_effective_swap_interval == val)
        return;

    if (val < 0 && !(wgl.extensions & QWGL_EXT_swap_control_tear)) {
        Com_Printf("Negative swap interval is not supported on this system.\n");
        val = -val;
    }

    if (wgl.SwapIntervalEXT && !wgl.SwapIntervalEXT(val))
        print_error("wglSwapIntervalEXT");
    else
        wgl_effective_swap_interval = val;
}

static vid_present_result_t wgl_swap_buffers(void)
{
    bool menu_idle_fp16 = wgl.hdr_float.current_config_float
                       && CL_ShouldYieldMenuIdleSpin();
    if (menu_idle_fp16) {
        /* Native WGL FP16 true-HDR can wedge the driver while presenting an
         * active, mapless 2D-only menu at vsync cadence.  screen.c limits
         * this state to a low-rate heartbeat; these frames use immediate
         * present and restore the user's gl_swapinterval as soon as a real
         * world/demo frame is active again. */
        wgl_apply_swap_interval_(0);
    } else {
        wgl_apply_swap_interval_(cl_esports_mode == ESPORTS_MAXIMUM ? 0 : Cvar_VariableInteger("gl_swapinterval"));
    }

    wgl_menu_idle_trace_("before_flush");
    if (menu_idle_fp16)
        glFlush();
    wgl_menu_idle_trace_("before_swap");
    vid_present_result_t r = { true, 0 };
    if (!SwapBuffers(win.dc)) {
        r.ok = false;
        r.native = GetLastError();
    }
    wgl_menu_idle_trace_("after_swap");
    return r;
}

static void wgl_swap_interval(int val)
{
    wgl_apply_swap_interval_(val);
}

static bool wgl_probe(void)
{
    return true;
}

static bool wgl_get_hdr_float_config_info(vid_hdr_float_config_info_t *out)
{
    if (!out)
        return false;
    *out = wgl.hdr_float;
    return wgl.handle != NULL;
}

const vid_driver_t vid_win32wgl = {
    .name = "win32wgl",

    .probe = wgl_probe,
    .init = wgl_init,
    .shutdown = wgl_shutdown,
    .pump_events = Win_PumpEvents,

    .get_mode_list = Win_GetModeList,
    .get_dpi_scale = Win_GetDpiScale,
    .set_mode = Win_SetMode,
    .update_gamma = Win_UpdateGamma,

    .get_proc_addr = wgl_get_proc_addr,
    .swap_buffers = wgl_swap_buffers,
    .swap_interval = wgl_swap_interval,

    .get_clipboard_data = Win_GetClipboardData,
    .set_clipboard_data = Win_SetClipboardData,

    .init_mouse = Win_InitMouse,
    .shutdown_mouse = Win_ShutdownMouse,
    .grab_mouse = Win_GrabMouse,
    .warp_mouse = Win_WarpMouse,
    .get_mouse_motion = Win_GetMouseMotion,

    .set_monitor_power = Win_SetMonitorPower,
    .set_shader_compile_heartbeat = Win_SetShaderCompileHeartbeat,
    .force_foreground = Win_ForceForeground,
    .get_hdr_float_config_info = wgl_get_hdr_float_config_info,
};
