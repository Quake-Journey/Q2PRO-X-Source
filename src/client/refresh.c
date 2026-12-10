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

// Main windowed and fullscreen graphics interface module. This module
// is used for both the software and OpenGL rendering versions of the
// Quake refresh engine.


#include "client.h"
#include "cvar_browser.h"
#include "demo_browser.h"
#include "serverbrowser.h"
#include "console_translate_overlay.h"

// Console variables that we need to access from this module
cvar_t      *vid_geometry;
cvar_t      *vid_modelist;
cvar_t      *vid_fullscreen;
cvar_t      *_vid_fullscreen;

const vid_driver_t  *vid;

#define MODE_GEOMETRY   1
#define MODE_FULLSCREEN 2
#define MODE_MODELIST   4

static int  mode_changed;

/* Shader dependencies are checked against desired cvars, not the previous
 * rendered frame's material snapshot. This also covers startup cfgs and a
 * sequence of commands executed before another frame can be drawn. */
enum { SHADER_NEED_BSP = 1, SHADER_NEED_BRICK = 2,
       SHADER_NEED_AVFX = 4, SHADER_NEED_POSTFX = 8 };

/* Requested features, independent of the current map or GPU capabilities.
 * Neutral child preferences (HDR exposure, cache mode, GPU lerp, etc.) are
 * deliberately absent. Their parent or complete CPU fallback owns them.
 * AVFX is guarded as a suite: its common material/sky/FBO pipeline has no
 * complete legacy implementation, even though some particles/entities do. */
static const struct {
    const char *name;
    float neutral;
    float initial; /* Cvar_Get default, including before renderer registration */
    bool integer;
    bool greater;  /* > neutral, otherwise != neutral */
} shader_features[] = {
    { "gl_bloom",            0,   0,   true,  false },
    { "gl_waterwarp",        0,   0,   true,  false },
    { "gl_hdr",              0,   0,   true,  true  },
    /* An already-created scRGB window still needs terminal shader encoding
     * when gl_hdr is subsequently disabled. Output is its own dependency. */
    { "gl_hdr_output",       0,   0,   true,  true  },
    { "gl_render_scale",     100, 100, true,  true  },
    { "gl_post_profile",     0,   0,   true,  true  },
    { "gl_post_contrast",    1,   1,   false, false },
    { "gl_post_vibrance",    0,   0,   false, false },
    { "gl_post_temperature", 0,   0,   false, false },
    { "gl_sharpen",          0,   0,   false, true  },
    { "gl_fog",              0,   1,   true,  true  },
    { "gl_cubemaps",         0,   0,   true,  false },
    { "r_glowmaps",          0,   1,   true,  false },
};

typedef struct {
    const char *name;
    int integer;
    float value;
} shader_cvar_proposal_t;

static float shader_dependency_value(const char *name, float fallback,
                                     bool integer, const shader_cvar_proposal_t *p)
{
    if (p && !Q_strcasecmp(name, p->name))
        return integer ? (float)p->integer : p->value;
    const cvar_t *v = Cvar_FindVar(name);
    return v ? (integer ? (float)v->integer : v->value) : fallback;
}

static unsigned shader_dependencies(const shader_cvar_proposal_t *p)
{
    unsigned required = 0;
    for (size_t i = 0; i < q_countof(shader_features); i++) {
        float v = shader_dependency_value(shader_features[i].name,
            shader_features[i].initial, shader_features[i].integer, p);
        if (shader_features[i].greater ? v > shader_features[i].neutral
                                      : v != shader_features[i].neutral)
            required |= 16u << i;
    }
    if (shader_dependency_value("gl_bsp_tessellation", 0, true, p) != 0)
        required |= SHADER_NEED_BSP;
    if (shader_dependency_value("gl_postfx", 0, true, p) != 0
        && shader_dependency_value("gl_postfx_mode", 0, true, p) != 0)
        required |= SHADER_NEED_POSTFX;
    if (shader_dependency_value("cl_avfx", 0, true, p) != 0
        && shader_dependency_value("cl_avfx_global_disable", 0, true, p) == 0)
        required |= SHADER_NEED_AVFX;
    if ((required & SHADER_NEED_AVFX)
        && shader_dependency_value("cl_avfx_surface_materials", 0, true, p) != 0
        && shader_dependency_value("cl_avfx_surface_materials_brick", 0, true, p) != 0
        && (shader_dependency_value("cl_avfx_surface_materials_brick_walls", 1, true, p) != 0
            || shader_dependency_value("cl_avfx_surface_materials_brick_floors", 1, true, p) != 0)
        && shader_dependency_value("cl_avfx_surface_materials_brick_geometry", 0, false, p) > 0)
        required |= SHADER_NEED_BRICK;
    return required;
}

bool CL_RendererCvarAllowed(const char *name, int integer, float value, from_t from)
{
    /* Engine capability fallback must still work on hardware without GLSL.
     * The renderer's capability/prewarm guards make that path safe. */
    if (from == FROM_CODE)
        return true;
    static const char *const relevant[] = {
        "gl_shaders", "gl_bsp_tessellation", "cl_avfx", "cl_avfx_global_disable",
        "gl_postfx", "gl_postfx_mode",
        "cl_avfx_surface_materials", "cl_avfx_surface_materials_brick",
        "cl_avfx_surface_materials_brick_walls", "cl_avfx_surface_materials_brick_floors",
        "cl_avfx_surface_materials_brick_geometry"
    };
    bool match = false;
    for (size_t i = 0; i < q_countof(relevant); i++)
        if (!Q_strcasecmp(name, relevant[i])) { match = true; break; }
    for (size_t i = 0; !match && i < q_countof(shader_features); i++)
        if (!Q_strcasecmp(name, shader_features[i].name)) match = true;
    if (!match)
        return true;

    const bool shader_switch = !Q_strcasecmp(name, "gl_shaders");
    const shader_cvar_proposal_t proposed = { name, integer, value };
    unsigned blocked;
    if (shader_switch) {
        if (integer > 0)
            return true;
        blocked = shader_dependencies(NULL);
    } else {
        if (shader_dependency_value("gl_shaders", 1, true, NULL) > 0)
            return true;
        /* Allow disabling/reducing an already-invalid inherited state. Only
         * newly activating a shader-dependent family is forbidden here. */
        blocked = shader_dependencies(&proposed) & ~shader_dependencies(NULL);
    }
    if (!blocked)
        return true;

    char reasons[2048] = "";
    if (blocked & SHADER_NEED_BSP)
        Q_strlcat(reasons, "gl_bsp_tessellation", sizeof(reasons));
    if (blocked & SHADER_NEED_BRICK) {
        if (reasons[0]) Q_strlcat(reasons, ", ", sizeof(reasons));
        Q_strlcat(reasons, "cl_avfx_surface_materials_brick_geometry", sizeof(reasons));
    }
    if (blocked & SHADER_NEED_AVFX) {
        if (reasons[0]) Q_strlcat(reasons, ", ", sizeof(reasons));
        Q_strlcat(reasons, "cl_avfx (AVFX)", sizeof(reasons));
    }
    if (blocked & SHADER_NEED_POSTFX) {
        if (reasons[0]) Q_strlcat(reasons, ", ", sizeof(reasons));
        Q_strlcat(reasons, "gl_postfx + gl_postfx_mode", sizeof(reasons));
    }
    for (size_t i = 0; i < q_countof(shader_features); i++) {
        if (!(blocked & (16u << i))) continue;
        if (reasons[0]) Q_strlcat(reasons, ", ", sizeof(reasons));
        Q_strlcat(reasons, shader_features[i].name, sizeof(reasons));
    }
    if (CL_RussianDisplayEnabled()) {
        if (shader_switch)
            Com_EPrintf("gl_shaders %d запрещён: включены %s. Требуется gl_shaders 1.\n", integer, reasons);
        else
            Com_EPrintf("Изменение %s запрещено при gl_shaders 0: %s требует gl_shaders 1.\n", name, reasons);
    } else {
        if (shader_switch)
            Com_EPrintf("gl_shaders %d rejected: enabled %s requires gl_shaders 1.\n", integer, reasons);
        else
            Com_EPrintf("%s rejected with gl_shaders 0: %s requires gl_shaders 1.\n", name, reasons);
    }
    return false;
}

/*
==========================================================================

HELPER FUNCTIONS

==========================================================================
*/

// 640x480 800x600 1024x768
// 640x480@75
// 640x480@75:32
// 640x480:32@75
bool VID_GetFullscreen(vrect_t *rc, int *freq_p, int *depth_p)
{
    unsigned long w, h, freq, depth;
    char *s;
    int mode;

    // fill in default parameters
    rc->x = 0;
    rc->y = 0;
    rc->width = 640;
    rc->height = 480;

    if (freq_p)
        *freq_p = 0;
    if (depth_p)
        *depth_p = 0;

    if (!vid_modelist || !vid_fullscreen)
        return false;

    s = vid_modelist->string;
    while (Q_isspace(*s))
        s++;
    if (!*s)
        return false;

    mode = 1;
    while (1) {
        if (!strncmp(s, "desktop", 7)) {
            s += 7;
            if (*s && !Q_isspace(*s)) {
                Com_DPrintf("Mode %d is malformed\n", mode);
                return false;
            }
            w = h = freq = depth = 0;
        } else {
            w = strtoul(s, &s, 10);
            if (*s != 'x' && *s != 'X') {
                Com_DPrintf("Mode %d is malformed\n", mode);
                return false;
            }
            h = strtoul(s + 1, &s, 10);
            freq = depth = 0;
            if (*s == '@') {
                freq = strtoul(s + 1, &s, 10);
                if (*s == ':') {
                    depth = strtoul(s + 1, &s, 10);
                }
            } else if (*s == ':') {
                depth = strtoul(s + 1, &s, 10);
                if (*s == '@') {
                    freq = strtoul(s + 1, &s, 10);
                }
            }
        }
        if (mode == vid_fullscreen->integer) {
            break;
        }
        while (Q_isspace(*s))
            s++;
        if (!*s) {
            Com_DPrintf("Mode %d not found\n", vid_fullscreen->integer);
            return false;
        }
        mode++;
    }

    // sanity check
    if (w < 320 || w > 8192 || h < 240 || h > 8192 || freq > 1000 || depth > 32) {
        Com_DPrintf("Mode %lux%lu@%lu:%lu doesn't look sane\n", w, h, freq, depth);
        return false;
    }

    rc->width = w;
    rc->height = h;

    if (freq_p)
        *freq_p = freq;
    if (depth_p)
        *depth_p = depth;

    return true;
}

// 640x480
// 640x480+0
// 640x480+0+0
// 640x480-100-100
bool VID_GetGeometry(vrect_t *rc)
{
    unsigned long w, h;
    long x, y;
    char *s;

    // fill in default parameters
    rc->x = 0;
    rc->y = 0;
    rc->width = 640;
    rc->height = 480;

    if (!vid_geometry)
        return false;

    s = vid_geometry->string;
    while (Q_isspace(*s))
        s++;
    if (!*s || *s == '-')
        return false;

    w = strtoul(s, &s, 10);
    if (*s != 'x' && *s != 'X') {
        Com_DPrintf("Geometry string is malformed\n");
        return false;
    }
    s++;
    while (Q_isspace(*s))
        s++;
    if (*s == '-')
        return false;
    h = strtoul(s, &s, 10);
    x = y = 0;
    errno = 0;
    if (*s == '+' || *s == '-') {
        x = strtol(s, &s, 10);
        if (*s == '+' || *s == '-') {
            y = strtol(s, &s, 10);
        }
    }

    // sanity check
    if (errno == ERANGE || x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX) {
        Com_DPrintf("Geometry position is out of range\n");
        return false;
    }

    if (w < 320 || w > 8192 || h < 240 || h > 8192) {
        Com_DPrintf("Geometry %lux%lu doesn't look sane\n", w, h);
        return false;
    }

    rc->x = x;
    rc->y = y;
    rc->width = w;
    rc->height = h;

    return true;
}

void VID_SetGeometry(const vrect_t *rc)
{
    char buffer[MAX_QPATH];

    if (!vid_geometry)
        return;

    Q_snprintf(buffer, sizeof(buffer), "%dx%d%+d%+d",
               rc->width, rc->height, rc->x, rc->y);
    Cvar_SetByVar(vid_geometry, buffer, FROM_CODE);
}

void VID_RequestModeChange(void)
{
    mode_changed |= MODE_FULLSCREEN;
}

void VID_ToggleFullscreen(void)
{
    // Q2PRO-X: Alt+Enter toggles vid_windowed (0 ↔ 1).
    // The fullscreen type (desktop or exclusive) is determined by
    // vid_fullscreen_type, which stays stable across toggles.
    // The changed handler on vid_windowed syncs the legacy transport
    // cvars (vid_fullscreen, vid_desktop_fullscreen, vid_geometry).
    cvar_t *vw = Cvar_FindVar("vid_windowed");
    if (vw) {
        int next = vw->integer ? 0 : 1;

        /* The vid_windowed changed callback is the ONE authority for both
         * legacy-mode synchronization and the in-place set_mode request.
         * FROM_CODE deliberately skips changed callbacks, so Alt+Enter must
         * use a user-origin assignment like an interactive console edit. */
        Cvar_UserSet(vw->name, next ? "1" : "0");
        return;
    }

    // Fallback: toggle desktop FS.
    cvar_t *dfs = Cvar_FindVar("vid_desktop_fullscreen");
    if (dfs) {
        Cvar_Set("vid_desktop_fullscreen", dfs->integer ? "0" : "1");
        Cbuf_AddText(&cmd_buffer, "vid_restart\n");
        return;
    }

    // Fallback: original exclusive fullscreen toggle
    if (!vid_fullscreen || !_vid_fullscreen)
        return;

    if (!vid_fullscreen->integer) {
        if (!_vid_fullscreen->integer) {
            Cvar_Set("_vid_fullscreen", "1");
        }
        Cbuf_AddText(&cmd_buffer, "set vid_fullscreen $_vid_fullscreen\n");
    } else {
        Cbuf_AddText(&cmd_buffer, "set vid_fullscreen 0\n");
    }
}

/*
==========================================================================

LOADING / SHUTDOWN

==========================================================================
*/

#ifdef _WIN32
extern const vid_driver_t   vid_win32wgl;
#endif

#if USE_WIN32EGL
extern const vid_driver_t   vid_win32egl;
#endif

#if USE_WAYLAND
extern const vid_driver_t   vid_wayland;
#endif

#if USE_X11
extern const vid_driver_t   vid_x11;
#endif

#if USE_SDL
extern const vid_driver_t   vid_sdl;
#endif

static const vid_driver_t *const vid_drivers[] = {
#ifdef _WIN32
    &vid_win32wgl,
#endif
#if USE_WIN32EGL
    &vid_win32egl,
#endif
#if USE_WAYLAND
    &vid_wayland,
#endif
#if USE_X11
    &vid_x11,
#endif
#if USE_SDL
    &vid_sdl,
#endif
    NULL
};

/*
============
CL_RunResfresh
============
*/
void CL_RunRefresh(void)
{
    if (!cls.ref_initialized) {
        return;
    }

    vid->pump_events();

    /* Native-WGL live HDR owns its complete renderer transaction before the
     * generic CVAR_REFRESH consumer can turn one toggle into two restarts. */
    if (CL_WglHdrTransition_RunFrame()) {
        cvar_modified &= ~CVAR_REFRESH;
        return;
    }

    if (mode_changed) {
        if (mode_changed & MODE_FULLSCREEN) {
            vid->set_mode();
            if (vid_fullscreen->integer) {
                Cvar_Set("_vid_fullscreen", vid_fullscreen->string);
            }
        } else {
            if (vid_fullscreen->integer) {
                if (mode_changed & MODE_MODELIST) {
                    vid->set_mode();
                }
            } else {
                if (mode_changed & MODE_GEOMETRY) {
                    vid->set_mode();
                }
            }
        }
        mode_changed = 0;
    }

    if (cvar_modified & CVAR_REFRESH) {
        CL_RestartRefresh(true);
        cvar_modified &= ~CVAR_REFRESH;
    } else if (cvar_modified & CVAR_FILES) {
        CL_RestartRefresh(false);
        cvar_modified &= ~CVAR_FILES;
    }
}

static void vid_geometry_changed(cvar_t *self)
{
    mode_changed |= MODE_GEOMETRY;
}

static void vid_fullscreen_changed(cvar_t *self)
{
    mode_changed |= MODE_FULLSCREEN;
}

static void vid_modelist_changed(cvar_t *self)
{
    mode_changed |= MODE_MODELIST;
}

static void vid_driver_g(genctx_t *ctx)
{
    for (int i = 0; vid_drivers[i]; i++)
        Prompt_AddMatch(ctx, vid_drivers[i]->name);
}

/*
============
CL_InitRefresh
============
*/
void CL_InitRefresh(void)
{
    char *modelist;
    int i;

    if (cls.ref_initialized) {
        return;
    }

    Cvar_Get("vid_ref", "gl", CVAR_ROM);

    /* Q2PRO-X 1.5: native WGL is the measured Windows default.  On the same
     * cold full-AVFX q2dm1 workload it completed prewarm in 20.2 s versus
     * 114.3 s for ANGLE/EGL.  EGL remains an explicit capture/true-HDR choice
     * and the normal fallback chain still probes it if WGL cannot initialize. */
#if defined(_WIN32)
#define Q2PROX_DEFAULT_VID_DRIVER "win32wgl"
#else
#define Q2PROX_DEFAULT_VID_DRIVER ""
#endif

    // Create the video variables so we know how to start the graphics drivers
    cvar_t *vid_driver = Cvar_Get("vid_driver", Q2PROX_DEFAULT_VID_DRIVER,
                                  CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    vid_driver->generator = vid_driver_g;
    /* Upgrade legacy empty value — `Cvar_Get` keeps an existing
     * empty cvar as-is, so old configs with `set vid_driver ""`
     * would still be empty here and the menu row reads `???`. Rewrite
     * to the platform default via FROM_CODE so we don't trip startup
     * autosave / refresh-restart paths. Preserves any explicit user
     * choice — only empty strings are upgraded. */
    if (Q2PROX_DEFAULT_VID_DRIVER[0] && !vid_driver->string[0])
        Cvar_SetByVar(vid_driver, Q2PROX_DEFAULT_VID_DRIVER, FROM_CODE);
    vid_fullscreen = Cvar_Get("vid_fullscreen", "0", CVAR_ARCHIVE);
    _vid_fullscreen = Cvar_Get("_vid_fullscreen", "1", CVAR_ARCHIVE);
    vid_geometry = Cvar_Get("vid_geometry", VID_GEOMETRY, CVAR_ARCHIVE);

    if (vid_fullscreen->integer) {
        Cvar_Set("_vid_fullscreen", vid_fullscreen->string);
    } else if (!_vid_fullscreen->integer) {
        Cvar_Set("_vid_fullscreen", "1");
    }

    Com_SetLastError("No available video driver");

    /* Q2PRO-X 2026-08-09 — session-only fault injection for the Win32
     * lifecycle fixture (Codex §3: "renderer fallback/init failure").  When
     * armed, the primary driver is brought up for real and then torn down
     * through the production shutdown path, forcing the genuine fallback
     * chain (window destroyed and re-created, desktop hotkeys/hook released
     * by Win_Shutdown).  One-shot: consumed on use, never persisted. */
    cvar_t *vid_debug_fail_first_init =
        Cvar_Get("vid_debug_fail_first_init", "0", 0);

    // Try to initialize selected driver first
    bool ok = false;
    for (i = 0; vid_drivers[i]; i++) {
        if (!strcmp(vid_drivers[i]->name, vid_driver->string)) {
            vid = vid_drivers[i];
            ok = R_Init(true);
            break;
        }
    }

    if (ok && vid_debug_fail_first_init->integer) {
        Com_WPrintf("vid_debug_fail_first_init: tearing down '%s' after a "
                    "successful init to exercise the real fallback path\n",
                    vid->name);
        R_Shutdown(true);
        Cvar_SetByVar(vid_debug_fail_first_init, "0", FROM_CODE);
        Com_SetLastError("vid_debug_fail_first_init consumed the primary driver");
        ok = false;
    }

    if (!vid_drivers[i] && vid_driver->string[0]) {
        Com_Printf("No such video driver: %s.\n"
                   "Available video drivers: ", vid_driver->string);
        for (int j = 0; vid_drivers[j]; j++) {
            if (j)
                Com_Printf(", ");
            Com_Printf("%s", vid_drivers[j]->name);
        }
        Com_Printf(".\n");
    }

    // Fall back to other available drivers
    if (!ok) {
        int tried = i;
        for (i = 0; vid_drivers[i]; i++) {
            if (i == tried || !vid_drivers[i]->probe || !vid_drivers[i]->probe())
                continue;
            vid = vid_drivers[i];
            if ((ok = R_Init(true)))
                break;
        }
    }

    if (!ok)
        Com_Error(ERR_FATAL, "Couldn't initialize refresh: %s", Com_GetLastError());

    /* Q2PRO-X: keep `vid_driver` in sync with the backend that
     * actually initialized. Covers both the happy path (no-op
     * when primary matched) and the fallback path (primary EGL
     * failed, WGL came up — we must publish "win32wgl" rather
     * than leave a stale "win32egl" in the cvar/menu). FROM_CODE
     * so we don't dirty the global cfg / trigger refresh-restart. */
    if (ok && vid && strcmp(vid_driver->string, vid->name))
        Cvar_SetByVar(vid_driver, vid->name, FROM_CODE);

    modelist = vid->get_mode_list();
    vid_modelist = Cvar_Get("vid_modelist", modelist, 0);
    Z_Free(modelist);

    vid->set_mode();

    cls.ref_initialized = true;

    vid_geometry->changed = vid_geometry_changed;
    vid_fullscreen->changed = vid_fullscreen_changed;
    vid_modelist->changed = vid_modelist_changed;

    mode_changed = 0;

    // Initialize the rest of graphics subsystems
    V_Init();
    SCR_Init();
    UI_Init();

    SCR_RegisterMedia();
    Con_RegisterMedia();
    CB_RegisterMedia();
    DB_RegisterMedia();
    SB_RegisterMedia();
    CTO_RegisterMedia();

    cvar_modified &= ~(CVAR_FILES | CVAR_REFRESH);
}

/*
============
CL_ShutdownRefresh
============
*/
void CL_ShutdownRefresh(void)
{
    if (!cls.ref_initialized) {
        return;
    }

    // Shutdown the rest of graphics subsystems
    V_Shutdown();
    SCR_Shutdown();
    UI_Shutdown();

    vid_geometry->changed = NULL;
    vid_fullscreen->changed = NULL;
    vid_modelist->changed = NULL;

    R_Shutdown(true);

    vid = NULL;

    cls.ref_initialized = false;

    // no longer active
    cls.active = ACT_MINIMIZED;

    Z_LeakTest(TAG_RENDERER);
}
