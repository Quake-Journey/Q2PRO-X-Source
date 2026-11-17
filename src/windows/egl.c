/*
Copyright (C) 2022 Andrey Nazarov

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
#include <EGL/egl.h>
#include <EGL/eglext.h>

static struct {
    void        *handle;
    EGLDisplay  dpy;
    EGLSurface  surf;
    EGLContext  ctx;
    bool        blob_cache_registered;
    /* Q2PRO-X 1.4 HDR-6A — VID_HDR_CS_* bitmask of HDR surface-colorspace
     * EGL extensions exposed by the active display.  Probed read-only in
     * egl_try_display() after eglInitialize, cleared on display release;
     * reported by gl_hdr_info via vid->get_hdr_colorspace_caps.  Diagnostic
     * only in 6A — no EGL_GL_COLORSPACE_* surface attribute is ever passed. */
    unsigned    hdr_colorspace_caps;
    /* Q2PRO-X 1.4 HDR-6B-pre — float pixel-format (FP16 surface) capability,
     * the Codex-bound ANGLE D3D11 true-HDR route.  Probed read-only in
     * egl_try_display (extension + config enumeration) and after window-
     * surface creation (is the ACTIVE config float?).  Cleared on display
     * release.  Diagnostic only — no float config is SELECTED yet (6B). */
    vid_hdr_float_config_info_t hdr_float;
} egl;

static cvar_t *gl_angle_backend;

#include "egl_import.h"

#define Q2PROX_ANGLE_BLOB_DIR          COM_Q2PROX_DIR "/shcache"
#define Q2PROX_ANGLE_BLOB_MAGIC        0x58474241u  /* 'A','B','G','X' */
/* ANGLE owns opaque D3D/Vulkan blobs, but their compatibility follows the
 * same shader/program contract as the renderer binary cache.  Keeping an
 * independent schema here caused 1.5 to accept month-old blobs after several
 * GLSL/flashlight revisions. */
#define Q2PROX_ANGLE_BLOB_SCHEMA       Q2PROX_SHADER_CACHE_EPOCH
#define Q2PROX_ANGLE_BLOB_MAX_KEY      (64 * 1024u)
#define Q2PROX_ANGLE_BLOB_MAX_VALUE    (32 * 1024 * 1024u)
#define Q2PROX_ANGLE_BLOB_FNV_BASIS    0xcbf29ce484222325ull

typedef void (EGLAPIENTRYP qegl_set_blob_func_t)(const void *key,
    EGLsizeiANDROID keySize, const void *value, EGLsizeiANDROID valueSize);
typedef EGLsizeiANDROID (EGLAPIENTRYP qegl_get_blob_func_t)(const void *key,
    EGLsizeiANDROID keySize, void *value, EGLsizeiANDROID valueSize);
typedef void (EGLAPIENTRYP qegl_set_blob_cache_funcs_android_t)(EGLDisplay dpy,
    qegl_set_blob_func_t set, qegl_get_blob_func_t get);

typedef struct {
    uint32_t magic;
    uint32_t schema;
    uint32_t key_len;
    uint32_t value_len;
    uint64_t key_hash;
} qegl_blob_header_t;

static uint64_t qegl_blob_fnv1a_(const void *data, size_t len)
{
    const byte *p = (const byte *)data;
    uint64_t h = Q2PROX_ANGLE_BLOB_FNV_BASIS;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static void qegl_blob_path_(char *dst, size_t dst_sz, uint64_t key_hash,
                            EGLsizeiANDROID key_size)
{
    Q_snprintf(dst, dst_sz, Q2PROX_ANGLE_BLOB_DIR
               "/angle_e%u_%016llx_%x.bin",
               Q2PROX_ANGLE_BLOB_SCHEMA,
               (unsigned long long)key_hash, (unsigned)key_size);
}

/* Remove only ANGLE blobs from older epochs.  Current-epoch files survive
 * every map load, vid_restart and ordinary process restart.  Correctness does
 * not depend on deletion: the epoch is also part of the filename and header,
 * so a failed prune still produces a cache miss rather than loading stale GPU
 * code.  This runs before ANGLE receives the callbacks. */
static void qegl_prune_old_angle_blobs_(void)
{
    char current_prefix[32];
    Q_snprintf(current_prefix, sizeof(current_prefix), "angle_e%u_",
               Q2PROX_ANGLE_BLOB_SCHEMA);
    const size_t current_prefix_len = strlen(current_prefix);
    int count = 0, removed = 0, failed = 0;
    void **list = FS_ListFiles(Q2PROX_ANGLE_BLOB_DIR, ".bin",
                               FS_TYPE_REAL, &count);

    if (list) {
        for (int i = 0; i < count; i++) {
            const char *name = (const char *)list[i];
            const char *base = strrchr(name, '/');
            base = base ? base + 1 : name;
            if (Q_strncasecmp(base, "angle_", 6) ||
                !Q_strncasecmp(base, current_prefix, current_prefix_len))
                continue;

            char rel[MAX_QPATH];
            if (strchr(name, '/'))
                Q_strlcpy(rel, name, sizeof(rel));
            else
                Q_snprintf(rel, sizeof(rel), "%s/%s",
                           Q2PROX_ANGLE_BLOB_DIR, name);
            const int ret = FS_RemoveFileEx(rel, FS_PATH_GAME);
            if (ret == Q_ERR_SUCCESS || ret == Q_ERR(ENOENT))
                removed++;
            else
                failed++;
        }
        FS_FreeList(list);
    }

    if (removed || failed) {
        Com_Printf("ANGLE blob cache epoch %u: removed %d stale file(s), "
                   "failures %d\n",
                   Q2PROX_ANGLE_BLOB_SCHEMA, removed, failed);
    }
}

static void qegl_angle_blob_set_(const void *key, EGLsizeiANDROID key_size,
                                 const void *value, EGLsizeiANDROID value_size)
{
    if (!key || key_size <= 0 || (unsigned)key_size > Q2PROX_ANGLE_BLOB_MAX_KEY)
        return;
    if (!value || value_size <= 0 || (unsigned)value_size > Q2PROX_ANGLE_BLOB_MAX_VALUE)
        return;

    const uint64_t key_hash = qegl_blob_fnv1a_(key, (size_t)key_size);
    char path[MAX_QPATH];
    qegl_blob_path_(path, sizeof(path), key_hash, key_size);

    const size_t total = sizeof(qegl_blob_header_t) + (size_t)key_size + (size_t)value_size;
    byte *buf = Z_TagMalloc(total, TAG_FILESYSTEM);
    qegl_blob_header_t hdr;
    hdr.magic = Q2PROX_ANGLE_BLOB_MAGIC;
    hdr.schema = Q2PROX_ANGLE_BLOB_SCHEMA;
    hdr.key_len = (uint32_t)key_size;
    hdr.value_len = (uint32_t)value_size;
    hdr.key_hash = key_hash;

    memcpy(buf, &hdr, sizeof(hdr));
    memcpy(buf + sizeof(hdr), key, (size_t)key_size);
    memcpy(buf + sizeof(hdr) + (size_t)key_size, value, (size_t)value_size);
    FS_WriteFile(path, buf, total);
    Z_Free(buf);
}

static EGLsizeiANDROID qegl_angle_blob_get_(const void *key,
                                            EGLsizeiANDROID key_size,
                                            void *value,
                                            EGLsizeiANDROID value_size)
{
    if (!key || key_size <= 0 || (unsigned)key_size > Q2PROX_ANGLE_BLOB_MAX_KEY)
        return 0;

    const uint64_t key_hash = qegl_blob_fnv1a_(key, (size_t)key_size);
    char path[MAX_QPATH];
    qegl_blob_path_(path, sizeof(path), key_hash, key_size);

    void *raw = NULL;
    int len = FS_LoadFileEx(path, &raw, 0, TAG_FILESYSTEM);
    if (len < (int)sizeof(qegl_blob_header_t) || !raw) {
        if (raw)
            FS_FreeFile(raw);
        return 0;
    }

    qegl_blob_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    const size_t need = sizeof(hdr) + (size_t)hdr.key_len + (size_t)hdr.value_len;
    bool ok = hdr.magic == Q2PROX_ANGLE_BLOB_MAGIC
           && hdr.schema == Q2PROX_ANGLE_BLOB_SCHEMA
           && hdr.key_hash == key_hash
           && hdr.key_len == (uint32_t)key_size
           && hdr.value_len <= Q2PROX_ANGLE_BLOB_MAX_VALUE
           && (size_t)len >= need
           && !memcmp((const byte *)raw + sizeof(hdr), key, (size_t)key_size);
    if (!ok) {
        FS_FreeFile(raw);
        FS_RemoveFileEx(path, 0);
        return 0;
    }

    EGLsizeiANDROID out_len = (EGLsizeiANDROID)hdr.value_len;
    if (value && value_size >= out_len) {
        memcpy(value,
               (const byte *)raw + sizeof(hdr) + (size_t)hdr.key_len,
               (size_t)out_len);
    }
    FS_FreeFile(raw);
    return out_len;
}

static void egl_register_angle_blob_cache(const char *path_label)
{
    const char *exts = qeglQueryString(egl.dpy, EGL_EXTENSIONS);
    if (!exts || !strstr(exts, "EGL_ANDROID_blob_cache"))
        return;

    qegl_set_blob_cache_funcs_android_t set_blob_cache =
        (qegl_set_blob_cache_funcs_android_t)qeglGetProcAddress("eglSetBlobCacheFuncsANDROID");
    if (!set_blob_cache)
        return;

    qegl_prune_old_angle_blobs_();
    set_blob_cache(egl.dpy, qegl_angle_blob_set_, qegl_angle_blob_get_);
    egl.blob_cache_registered = true;
    Com_Printf("[%s] ANGLE blob cache registered under " Q2PROX_ANGLE_BLOB_DIR "\n",
               path_label);
}

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE                          0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE                     0x3203
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE             0x3209
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE    0x320A
#define EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE              0x3208
#endif

#ifndef EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE             0x3450
#endif

#ifndef EGL_EXPERIMENTAL_PRESENT_PATH_ANGLE
#define EGL_EXPERIMENTAL_PRESENT_PATH_ANGLE              0x33A4
#define EGL_EXPERIMENTAL_PRESENT_PATH_FAST_ANGLE         0x33A9
#endif

enum {
    QEGL_EXT_PLATFORM_BASE = BIT(0),
    QEGL_ANGLE_PLATFORM_ANGLE = BIT(1),
    QEGL_ANGLE_PLATFORM_D3D = BIT(2),
    QEGL_ANGLE_PRESENT_PATH = BIT(3),
    QEGL_ANGLE_PLATFORM_VULKAN = BIT(4),
};

typedef struct {
    const char *name;
    const char *label;
    EGLint      type;
    unsigned   required_extension;
    bool       use_d3d_present_path;
} qegl_angle_backend_t;

static const qegl_angle_backend_t qegl_angle_vulkan = {
    "vulkan",
    "ANGLE Vulkan platform display",
    EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
    QEGL_ANGLE_PLATFORM_VULKAN,
    false
};

static const qegl_angle_backend_t qegl_angle_d3d11 = {
    "d3d11",
    "ANGLE D3D11 platform display",
    EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
    QEGL_ANGLE_PLATFORM_D3D,
    true
};

static unsigned parse_no_display_extensions(const char *s)
{
    static const char *const extnames[] = {
        "EGL_EXT_platform_base",
        "EGL_ANGLE_platform_angle",
        "EGL_ANGLE_platform_angle_d3d",
        "EGL_ANGLE_experimental_present_path",
        "EGL_ANGLE_platform_angle_vulkan",
        NULL
    };

    return Com_ParseExtensionString(s, extnames);
}

static PFNEGLGETPLATFORMDISPLAYPROC egl_get_platform_display_proc(void)
{
    PFNEGLGETPLATFORMDISPLAYPROC getPlatformDisplay;

    getPlatformDisplay =
        (PFNEGLGETPLATFORMDISPLAYPROC)Sys_GetProcAddress(egl.handle, "eglGetPlatformDisplay");
    if (!getPlatformDisplay) {
        getPlatformDisplay =
            (PFNEGLGETPLATFORMDISPLAYPROC)Sys_GetProcAddress(egl.handle, "eglGetPlatformDisplayEXT");
    }
    if (!getPlatformDisplay) {
        getPlatformDisplay =
            (PFNEGLGETPLATFORMDISPLAYPROC)qeglGetProcAddress("eglGetPlatformDisplay");
    }
    if (!getPlatformDisplay) {
        getPlatformDisplay =
            (PFNEGLGETPLATFORMDISPLAYPROC)qeglGetProcAddress("eglGetPlatformDisplayEXT");
    }

    return getPlatformDisplay;
}

static EGLDisplay egl_get_angle_display(const qegl_angle_backend_t *backend)
{
    const char *extensions;
    unsigned extmask;
    PFNEGLGETPLATFORMDISPLAYPROC getPlatformDisplay;
    EGLAttrib attrs[9];
    int n = 0;

    extensions = qeglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    extmask = parse_no_display_extensions(extensions);

    if ((extmask & (QEGL_EXT_PLATFORM_BASE | QEGL_ANGLE_PLATFORM_ANGLE | backend->required_extension))
        != (QEGL_EXT_PLATFORM_BASE | QEGL_ANGLE_PLATFORM_ANGLE | backend->required_extension)) {
        Com_DPrintf("ANGLE %s platform display unavailable (extensions: %s)\n",
                    backend->name, extensions ? extensions : "<null>");
        return EGL_NO_DISPLAY;
    }

    getPlatformDisplay = egl_get_platform_display_proc();
    if (!getPlatformDisplay) {
        Com_DPrintf("ANGLE %s platform display unavailable (eglGetPlatformDisplay missing)\n",
                    backend->name);
        return EGL_NO_DISPLAY;
    }

    attrs[n++] = EGL_PLATFORM_ANGLE_TYPE_ANGLE;
    attrs[n++] = backend->type;

    if (backend->type == EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE) {
        attrs[n++] = EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE;
        attrs[n++] = EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE;
    }
    if (backend->use_d3d_present_path && (extmask & QEGL_ANGLE_PRESENT_PATH)) {
        attrs[n++] = EGL_EXPERIMENTAL_PRESENT_PATH_ANGLE;
        attrs[n++] = EGL_EXPERIMENTAL_PRESENT_PATH_FAST_ANGLE;
    }
    attrs[n++] = EGL_NONE;

    Com_DPrintf("Trying %s%s\n", backend->label,
                (backend->use_d3d_present_path && (extmask & QEGL_ANGLE_PRESENT_PATH)) ?
                " (FAST present path)" : "");
    return getPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE,
                              (void *)EGL_DEFAULT_DISPLAY, attrs);
}

static bool egl_backend_allowed(const char *wanted, const char *backend)
{
    if (!wanted || !*wanted || !Q_stricmp(wanted, "auto"))
        return true;
    return !Q_stricmp(wanted, backend);
}

static bool egl_backend_is_auto(const char *wanted)
{
    return !wanted || !*wanted || !Q_stricmp(wanted, "auto");
}

static void egl_shutdown(void)
{
    if (egl.dpy) {
        qeglMakeCurrent(egl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

        if (egl.ctx)
            qeglDestroyContext(egl.dpy, egl.ctx);

        if (egl.surf)
            qeglDestroySurface(egl.dpy, egl.surf);

        qeglTerminate(egl.dpy);
    }

    egl_shutdown_import();
    Win_Shutdown();

    memset(&egl, 0, sizeof(egl));
}

static void print_error(const char *what)
{
    Com_EPrintf("%s failed with error %#x\n", what, qeglGetError());
}

static void egl_read_basic_config_attrs(EGLConfig config,
                                        int *r, int *g, int *b, int *a,
                                        int *depth, int *stencil, int *samples)
{
    EGLint v = 0;
    if (r && qeglGetConfigAttrib(egl.dpy, config, EGL_RED_SIZE, &v))     *r = v;
    if (g && qeglGetConfigAttrib(egl.dpy, config, EGL_GREEN_SIZE, &v))   *g = v;
    if (b && qeglGetConfigAttrib(egl.dpy, config, EGL_BLUE_SIZE, &v))    *b = v;
    if (a && qeglGetConfigAttrib(egl.dpy, config, EGL_ALPHA_SIZE, &v))   *a = v;
    if (depth && qeglGetConfigAttrib(egl.dpy, config, EGL_DEPTH_SIZE, &v))   *depth = v;
    if (stencil && qeglGetConfigAttrib(egl.dpy, config, EGL_STENCIL_SIZE, &v)) *stencil = v;
    if (samples && qeglGetConfigAttrib(egl.dpy, config, EGL_SAMPLES, &v))    *samples = v;
}

static void egl_probe_matching_fp16_config(void)
{
    if (!egl.hdr_float.ext_pixel_format_float)
        return;

    /* HDR-6B-pre decisive probe: can ANGLE provide a FP16 window config that
     * preserves the depth / stencil / MSAA shape of the config the renderer
     * actually selected today?  This is stricter than the generic "best FP16"
     * probe above and is the one that predicts whether HDR-6B can keep the
     * accepted AVFX stars 8-bit stencil invariant. */
    const EGLint samples = egl.hdr_float.current_samples;
    const EGLint attr[] = {
        EGL_SURFACE_TYPE,              EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE,           EGL_OPENGL_ES3_BIT,
        EGL_COLOR_COMPONENT_TYPE_EXT,  EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT,
        EGL_RED_SIZE,                  16,
        EGL_GREEN_SIZE,                16,
        EGL_BLUE_SIZE,                 16,
        EGL_ALPHA_SIZE,                16,
        EGL_DEPTH_SIZE,                egl.hdr_float.current_depth,
        EGL_STENCIL_SIZE,              egl.hdr_float.current_stencil,
        EGL_SAMPLE_BUFFERS,            samples > 0,
        EGL_SAMPLES,                   samples,
        EGL_NONE
    };

    EGLint n = 0;
    if (qeglChooseConfig(egl.dpy, attr, NULL, 0, &n))
        egl.hdr_float.matching_fp16_configs = n;

    EGLConfig match;
    EGLint mn = 0;
    if (qeglChooseConfig(egl.dpy, attr, &match, 1, &mn) && mn > 0) {
        egl.hdr_float.have_matching = true;
        egl_read_basic_config_attrs(match,
            &egl.hdr_float.matching_r,
            &egl.hdr_float.matching_g,
            &egl.hdr_float.matching_b,
            &egl.hdr_float.matching_a,
            &egl.hdr_float.matching_depth,
            &egl.hdr_float.matching_stencil,
            &egl.hdr_float.matching_samples);
    }
}

static bool choose_config(r_opengl_config_t cfg, EGLConfig *config)
{
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 5,
        EGL_GREEN_SIZE, 5,
        EGL_BLUE_SIZE, 5,
        EGL_DEPTH_SIZE, cfg.depthbits,
        EGL_STENCIL_SIZE, cfg.stencilbits,
        EGL_SAMPLE_BUFFERS, (bool)cfg.multisamples,
        EGL_SAMPLES, cfg.multisamples,
        EGL_NONE
    };

    EGLint num_configs;
    if (!qeglChooseConfig(egl.dpy, cfg_attr, config, 1, &num_configs)) {
        print_error("eglChooseConfig");
        return false;
    }

    if (num_configs == 0) {
        /* Benign: ANGLE doesn't always publish a config matching the
         * requested MSAA + RGB565 + depth/stencil combination.  The
         * caller falls back to the failsafe config (no MSAA, 24-bit
         * depth), which almost always succeeds.  Demoting from
         * Com_EPrintf so the red alert no longer scares users on
         * normal startup; the caller still prints the visible
         * "Trying failsafe config" line, and if the failsafe also
         * misses a real Com_WPrintf fires. */
        Com_DPrintf("eglChooseConfig returned 0 configs\n");
        return false;
    }

    return true;
}

/* Q2PRO-X 1.4 HDR-6B — select an FP16 (R16G16B16A16 float) window config that
 * preserves the renderer's requested depth/stencil/MSAA shape, for true-HDR
 * scRGB output (Codex binding: FP16 swapchain via EGL_EXT_pixel_format_float;
 * NO EGL_GL_COLORSPACE attributes anywhere on this route).
 *
 * eglChooseConfig treats sizes as MINIMA, so the returned config is
 * POST-VERIFIED: stencil must equal cfg.stencilbits (the AVFX stars sky-
 * stencil invariant — never silently accept a stencil-degraded FP16 surface),
 * samples must equal cfg.multisamples, depth must be >= cfg.depthbits.
 * Any miss -> false, and the caller falls through to the accepted fixed
 * config with reason backend_no_fp16_surface. */
static bool choose_config_fp16(r_opengl_config_t cfg, EGLConfig *config)
{
    const EGLint fp16_attr[] = {
        EGL_SURFACE_TYPE,              EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE,           EGL_OPENGL_ES3_BIT,
        EGL_COLOR_COMPONENT_TYPE_EXT,  EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT,
        EGL_RED_SIZE,                  16,
        EGL_GREEN_SIZE,                16,
        EGL_BLUE_SIZE,                 16,
        EGL_ALPHA_SIZE,                16,
        EGL_DEPTH_SIZE,                cfg.depthbits,
        EGL_STENCIL_SIZE,              cfg.stencilbits,
        EGL_SAMPLE_BUFFERS,            (bool)cfg.multisamples,
        EGL_SAMPLES,                   cfg.multisamples,
        EGL_NONE
    };

    EGLint num_configs = 0;
    if (!qeglChooseConfig(egl.dpy, fp16_attr, config, 1, &num_configs) || num_configs < 1) {
        Com_DPrintf("HDR-6B: no FP16 window config for depth %d stencil %d samples %d\n",
                    cfg.depthbits, cfg.stencilbits, cfg.multisamples);
        return false;
    }

    int r = 0, g = 0, b = 0, a = 0, depth = 0, stencil = 0, samples = 0;
    egl_read_basic_config_attrs(*config, &r, &g, &b, &a, &depth, &stencil, &samples);
    if (stencil != cfg.stencilbits || samples != cfg.multisamples || depth < cfg.depthbits) {
        Com_WPrintf("HDR-6B: FP16 config shape mismatch (got d%d s%d ms%d, need d>=%d s==%d ms==%d) - keeping fixed config\n",
                    depth, stencil, samples, cfg.depthbits, cfg.stencilbits, cfg.multisamples);
        return false;
    }

    return true;
}

/* Release partial EGL state without destroying the loaded library / window.
 * Used between fallback attempts. */
static void egl_release_display(void)
{
    if (egl.dpy) {
        qeglMakeCurrent(egl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (egl.ctx) {
            qeglDestroyContext(egl.dpy, egl.ctx);
            egl.ctx = NULL;
        }
        if (egl.surf) {
            qeglDestroySurface(egl.dpy, egl.surf);
            egl.surf = NULL;
        }
        qeglTerminate(egl.dpy);
        egl.dpy = NULL;
    }
    egl.hdr_colorspace_caps = 0;    /* HDR-6A: caps die with the display */
    memset(&egl.hdr_float, 0, sizeof(egl.hdr_float));   /* HDR-6B-pre */
}

/* Run a full init attempt against a specific EGLDisplay.
 * Returns true on success, false otherwise.
 * Caller must call egl_release_display() before retrying.
 * allow_fp16 (HDR-6B): true ONLY for the ANGLE D3D11 attempt — the bound
 * true-HDR route; Vulkan / legacy attempts never select FP16 (reason
 * backend_not_angle_d3d11).  Threaded as a parameter per the design rule:
 * do NOT string-match path_label. */
static bool egl_try_display(EGLDisplay dpy, const char *path_label, bool allow_fp16)
{
    egl.dpy = dpy;
    egl.blob_cache_registered = false;

    EGLint egl_major, egl_minor;
    if (!qeglInitialize(egl.dpy, &egl_major, &egl_minor)) {
        Com_WPrintf("[%s] eglInitialize failed (error %#x)\n", path_label, qeglGetError());
        return false;
    }

    if (egl_major == 1 && egl_minor < 5) {
        Com_WPrintf("[%s] EGL %d.%d too old (need >= 1.5)\n", path_label, egl_major, egl_minor);
        return false;
    }

    Com_DPrintf("[%s] EGL_VENDOR: %s\n", path_label, qeglQueryString(egl.dpy, EGL_VENDOR));
    Com_DPrintf("[%s] EGL_VERSION: %s\n", path_label, qeglQueryString(egl.dpy, EGL_VERSION));
    Com_DPrintf("[%s] EGL_CLIENT_APIS: %s\n", path_label, qeglQueryString(egl.dpy, EGL_CLIENT_APIS));

    egl_register_angle_blob_cache(path_label);

    /* Q2PRO-X 1.4 HDR-6A — read-only probe of HDR surface-colorspace EGL
     * extensions on this display (diagnostic for gl_hdr_info; 6A passes NO
     * colorspace surface attribute).  Com_ParseExtensionString, not strstr:
     * "..._scrgb" would substring-match inside "..._scrgb_linear".  Bit
     * order MUST match the VID_HDR_CS_* defines in inc/client/video.h.
     * Re-runs naturally on every vid_restart / display-fallback retry. */
    {
        static const char *const hdr_cs_extnames[] = {
            "EGL_KHR_gl_colorspace",                /* VID_HDR_CS_KHR_GL_COLORSPACE */
            "EGL_EXT_gl_colorspace_scrgb",          /* VID_HDR_CS_SCRGB */
            "EGL_EXT_gl_colorspace_scrgb_linear",   /* VID_HDR_CS_SCRGB_LINEAR */
            "EGL_EXT_gl_colorspace_bt2020_linear",  /* VID_HDR_CS_BT2020_LINEAR */
            "EGL_EXT_gl_colorspace_bt2020_pq",      /* VID_HDR_CS_BT2020_PQ */
            NULL
        };
        const char *exts = qeglQueryString(egl.dpy, EGL_EXTENSIONS);
        egl.hdr_colorspace_caps = Com_ParseExtensionString(exts ? exts : "", hdr_cs_extnames);

        /* Q2PRO-X 1.4 HDR-6B-pre — float pixel-format (FP16) capability probe
         * (Codex HDR-6B binding: the ANGLE D3D11 true-HDR route selects an
         * EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT config so ANGLE creates an
         * R16G16B16A16_FLOAT swapchain; Windows composes FP16 as scRGB).
         * Read-only enumeration: counts float ES3 WINDOW configs and captures
         * the best 16-bit RGBA candidate's attributes.  NOTHING is selected
         * here — the active surface still uses the accepted fixed config. */
        memset(&egl.hdr_float, 0, sizeof(egl.hdr_float));
        {
            static const char *const float_extnames[] = {
                "EGL_EXT_pixel_format_float",
                NULL
            };
            egl.hdr_float.ext_pixel_format_float =
                Com_ParseExtensionString(exts ? exts : "", float_extnames) & BIT(0);
        }
        if (egl.hdr_float.ext_pixel_format_float) {
            /* Count all float ES3 window configs (no size constraint). */
            const EGLint count_attr[] = {
                EGL_SURFACE_TYPE,              EGL_WINDOW_BIT,
                EGL_RENDERABLE_TYPE,           EGL_OPENGL_ES3_BIT,
                EGL_COLOR_COMPONENT_TYPE_EXT,  EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT,
                EGL_NONE
            };
            EGLint n = 0;
            if (qeglChooseConfig(egl.dpy, count_attr, NULL, 0, &n))
                egl.hdr_float.float_window_configs = n;

            /* Best FP16 candidate: 16-bit RGBA float window config. */
            const EGLint best_attr[] = {
                EGL_SURFACE_TYPE,              EGL_WINDOW_BIT,
                EGL_RENDERABLE_TYPE,           EGL_OPENGL_ES3_BIT,
                EGL_COLOR_COMPONENT_TYPE_EXT,  EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT,
                EGL_RED_SIZE,                  16,
                EGL_GREEN_SIZE,                16,
                EGL_BLUE_SIZE,                 16,
                EGL_ALPHA_SIZE,                16,
                EGL_NONE
            };
            EGLConfig best;
            EGLint bn = 0;
            if (qeglChooseConfig(egl.dpy, best_attr, &best, 1, &bn) && bn > 0) {
                EGLint v = 0;
                egl.hdr_float.have_best = true;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_RED_SIZE, &v))     egl.hdr_float.best_r = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_GREEN_SIZE, &v))   egl.hdr_float.best_g = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_BLUE_SIZE, &v))    egl.hdr_float.best_b = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_ALPHA_SIZE, &v))   egl.hdr_float.best_a = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_DEPTH_SIZE, &v))   egl.hdr_float.best_depth = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_STENCIL_SIZE, &v)) egl.hdr_float.best_stencil = v;
                if (qeglGetConfigAttrib(egl.dpy, best, EGL_SAMPLES, &v))      egl.hdr_float.best_samples = v;
            }
        }
    }

    if (!qeglBindAPI(EGL_OPENGL_ES_API)) {
        Com_WPrintf("[%s] eglBindAPI failed (error %#x)\n", path_label, qeglGetError());
        return false;
    }

    r_opengl_config_t cfg = R_GetGLConfig();

    /* Q2PRO-X 1.4 HDR-6B — gate-evaluated FP16 window-config selection
     * (true-HDR scRGB output).  All gates re-evaluate on every vid_restart
     * (gl_hdr_output carries CVAR_REFRESH).  Cvar access via
     * Cvar_VariableInteger: the q2pro-x cfgs exec before video init, so the
     * user's values exist here even though the renderer's Cvar_Get with
     * flags runs later in R_Init; a fresh default of 0 = SDR = correct.
     * On any gate/selection failure the code falls through UNCHANGED to the
     * accepted fixed-config ladder below — never a degraded FP16 surface. */
    EGLConfig config;
    bool config_chosen = false;
    egl.hdr_float.fp16_selected = false;
    egl.hdr_float.fp16_fail_reason = VID_FP16_NOT_ATTEMPTED;
    if (Cvar_VariableInteger("gl_hdr") > 0 && Cvar_VariableInteger("gl_hdr_output") > 0) {
        if (!allow_fp16) {
            egl.hdr_float.fp16_fail_reason = VID_FP16_NOT_ANGLE_D3D11;
        } else {
            vid_hdr_output_info_t hi;
            win_get_dxgi_hdr_info(&hi);
            if (hi.status != VID_HDR_PROBE_OK) {
                egl.hdr_float.fp16_fail_reason = VID_FP16_DISPLAY_NOT_HDR;
            } else if (!VID_HDR_WINDOWS_HDR_SETTING_ENABLED(&hi)) {
                egl.hdr_float.fp16_fail_reason = VID_FP16_WINDOWS_HDR_OFF;
            } else if (!egl.hdr_float.ext_pixel_format_float) {
                egl.hdr_float.fp16_fail_reason = VID_FP16_NO_FLOAT_EXT;
            } else {
                bool fp16_ok = choose_config_fp16(cfg, &config);
                if (!fp16_ok) {
                    /* PO smoke 2026-06-10 (condump 1.txt): on rigs where the
                     * PRIMARY cfg shape has no matching config even in fixed
                     * format (e.g. MSAA request ANGLE D3D11 never publishes —
                     * "Trying failsafe config" fires on every start), the
                     * fixed ladder lives on the FAILSAFE shape (24-bit depth +
                     * 8-bit stencil, no MSAA).  The FP16 surface must match
                     * the shape the fixed path ACTUALLY runs with — so retry
                     * FP16 with the failsafe shape, but ONLY when the fixed
                     * primary would fail too (never degrade MSAA/shape vs a
                     * working fixed primary).  No stencil-less FP16 tier ever
                     * (Codex binding: never silently drop stencil). */
                    EGLConfig scratch;
                    if (!choose_config(cfg, &scratch)) {
                        r_opengl_config_t fp16_failsafe = { .depthbits = 24, .stencilbits = 8 };
                        fp16_ok = choose_config_fp16(fp16_failsafe, &config);
                        if (fp16_ok)
                            Com_Printf("[%s] true-HDR FP16 using failsafe shape (24-bit depth + 8-bit stencil)\n",
                                       path_label);
                    }
                }
                if (fp16_ok) {
                    config_chosen = true;
                    egl.hdr_float.fp16_selected = true;
                    egl.hdr_float.fp16_fail_reason = VID_FP16_OK;
                    Com_Printf("[%s] true-HDR FP16 window config selected (scRGB output)\n",
                               path_label);
                } else {
                    egl.hdr_float.fp16_fail_reason = VID_FP16_NO_FP16_SURFACE;
                    Com_Printf("[%s] true-HDR requested but no matching FP16 config - staying on SDR surface\n",
                               path_label);
                }
            }
        }
    }

    if (!config_chosen && !choose_config(cfg, &config)) {
        Com_Printf("[%s] Trying failsafe config (24-bit depth + 8-bit stencil)\n", path_label);
        /* 2026-05-31 — failsafe MUST request 8-bit stencil; without it
         * the AVFX dedicated stars geometry pass cannot mark
         * AVFX_STENCIL_BIT_SKY in `R_DrawSkyBox` and silently falls
         * back to the legacy in-shader UBO catalog loop (≈180 stars).
         * The original failsafe asked only for 24-bit depth which is
         * how PO's RTX 5090 + ANGLE D3D11 ended up with stencilbits=0
         * after the first MSAA-bearing config was rejected. */
        r_opengl_config_t failsafe = { .depthbits = 24, .stencilbits = 8 };
        if (!choose_config(failsafe, &config)) {
            Com_Printf("[%s] failsafe with stencil failed, retrying without stencil\n", path_label);
            r_opengl_config_t failsafe_no_stencil = { .depthbits = 24 };
            if (!choose_config(failsafe_no_stencil, &config)) {
                Com_WPrintf("[%s] failsafe config also failed\n", path_label);
                return false;
            }
        }
    }

    egl_read_basic_config_attrs(config,
        &egl.hdr_float.current_r,
        &egl.hdr_float.current_g,
        &egl.hdr_float.current_b,
        &egl.hdr_float.current_a,
        &egl.hdr_float.current_depth,
        &egl.hdr_float.current_stencil,
        &egl.hdr_float.current_samples);

    if (egl.hdr_float.ext_pixel_format_float) {
        EGLint comp_type = 0;
        if (qeglGetConfigAttrib(egl.dpy, config, EGL_COLOR_COMPONENT_TYPE_EXT, &comp_type)) {
            egl.hdr_float.current_config_known = true;
            egl.hdr_float.current_config_float =
                (comp_type == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT);
        }
        egl_probe_matching_fp16_config();
    }

    egl.surf = qeglCreateWindowSurface(egl.dpy, config, win.wnd, NULL);
    if (!egl.surf) {
        Com_WPrintf("[%s] eglCreateWindowSurface failed (error %#x)\n", path_label, qeglGetError());
        return false;
    }

    /* Q2PRO-X 1.4 HDR-6B-pre — record whether the ACTIVE window config is a
     * float (FP16) one.  In 6B-pre this is expected to be "fixed" (we never
     * select a float config yet); the line in gl_hdr_info proves it honestly.
     * Attribute only meaningful when EGL_EXT_pixel_format_float is present. */
    if (egl.hdr_float.ext_pixel_format_float) {
        EGLint comp_type = 0;
        if (qeglGetConfigAttrib(egl.dpy, config, EGL_COLOR_COMPONENT_TYPE_EXT, &comp_type)) {
            egl.hdr_float.current_config_known = true;
            egl.hdr_float.current_config_float =
                (comp_type == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT);
        }
    }

    /* Codex B4.1 follow-up Fix 6 — try the most capable ES context
     * first so SSBO-capable renderers (GLES 3.1+) light up the full
     * real catalog tier instead of silently dropping to UBO fallback.
     * Order: ES 3.2 → ES 3.1 → ES 3.0.  Stops at the first one that
     * succeeds.  Honors `cfg.major_ver` / `cfg.minor_ver` when the
     * user explicitly pinned a version via `gl_profile`. */
#ifndef EGL_CONTEXT_MINOR_VERSION
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#endif
    const struct {
        EGLint major;
        EGLint minor;
        const char *label;
    } ver_attempts[] = {
        { 3, 2, "ES 3.2" },
        { 3, 1, "ES 3.1" },
        { 3, 0, "ES 3.0" },
    };
    egl.ctx = EGL_NO_CONTEXT;
    EGLint user_major = cfg.major_ver;
    EGLint user_minor = cfg.minor_ver;
    for (size_t i = 0; i < q_countof(ver_attempts); i++) {
        EGLint major = ver_attempts[i].major;
        EGLint minor = ver_attempts[i].minor;
        /* If the user pinned a version via `gl_profile`, only try the
         * matching attempt (exact major+minor).  Otherwise iterate
         * the fallback list. */
        if (user_major > 0) {
            if (major != user_major) continue;
            if (minor != user_minor) continue;
        }
        EGLint ctx_attr[] = {
            EGL_CONTEXT_MAJOR_VERSION, major,
            EGL_CONTEXT_MINOR_VERSION, minor,
            EGL_CONTEXT_OPENGL_DEBUG, cfg.debug,
            EGL_NONE
        };
        egl.ctx = qeglCreateContext(egl.dpy, config, EGL_NO_CONTEXT, ctx_attr);
        if (egl.ctx) {
            Com_Printf("[%s] eglCreateContext succeeded at %s\n", path_label, ver_attempts[i].label);
            break;
        }
    }
    if (!egl.ctx) {
        Com_WPrintf("[%s] eglCreateContext failed at every ES 3.x level (last error %#x)\n",
                    path_label, qeglGetError());
        return false;
    }

    if (!qeglMakeCurrent(egl.dpy, egl.surf, egl.surf, egl.ctx)) {
        Com_WPrintf("[%s] eglMakeCurrent failed (error %#x)\n", path_label, qeglGetError());
        return false;
    }

    Com_Printf("win32egl initialized via %s\n", path_label);
    return true;
}

static bool egl_init(void)
{
    if (!egl_init_import()) {
        Com_EPrintf("egl_init_import failed: %s\n", Com_GetLastError());
        return false;
    }

    // create the main window
    Win_Init();

    gl_angle_backend = Cvar_Get("gl_angle_backend", "auto", CVAR_ARCHIVE | CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    const char *wanted_backend = gl_angle_backend ? gl_angle_backend->string : "auto";
    bool auto_backend = egl_backend_is_auto(wanted_backend);

    if (!auto_backend &&
        Q_stricmp(wanted_backend, qegl_angle_vulkan.name) &&
        Q_stricmp(wanted_backend, qegl_angle_d3d11.name)) {
        Com_WPrintf("Unknown gl_angle_backend '%s', using auto\n", wanted_backend);
        wanted_backend = "auto";
        auto_backend = true;
    }

    /* Keep `auto` on the stable ANGLE D3D11 path.  ANGLE Vulkan can
     * expose ES 3.1/3.2 features, but the current renderer state/depth
     * stack is not yet production-safe on that backend (PO smoke:
     * models bleeding through walls, jittering world depth, broken
     * flashlight projection).  Vulkan remains available only through
     * explicit `gl_angle_backend vulkan` for future renderer work. */
    const qegl_angle_backend_t *const backends[] = {
        &qegl_angle_d3d11,
        &qegl_angle_vulkan,
    };
    for (size_t i = 0; i < q_countof(backends); i++) {
        const qegl_angle_backend_t *backend = backends[i];

        if (!egl_backend_allowed(wanted_backend, backend->name))
            continue;

        EGLDisplay dpy = egl_get_angle_display(backend);
        if (!dpy)
            continue;

        if (egl_try_display(dpy, backend->label, backend == &qegl_angle_d3d11))
            return true;

        Com_WPrintf("%s failed%s\n", backend->label,
                    auto_backend ? ", trying next backend" : "");
        egl_release_display();
        if (!auto_backend)
            goto fail;
    }

    if (!auto_backend)
        goto fail;

    /* Last resort: legacy eglGetDisplay.  On ANGLE this generally
     * resolves to D3D11, so it remains after the explicit D3D11 path. */
    EGLDisplay dpy = qeglGetDisplay(win.dc);
    if (!dpy) {
        Com_EPrintf("legacy eglGetDisplay returned NULL\n");
        goto fail;
    }
    if (egl_try_display(dpy, "legacy eglGetDisplay", false))
        return true;

fail:
    egl_shutdown();
    return false;
}

static void *egl_get_proc_addr(const char *sym)
{
    return qeglGetProcAddress(sym);
}

static vid_present_result_t egl_swap_buffers(void)
{
    vid_present_result_t r = { true, 0 };

    /* eglSwapBuffers reports failure with EGL_FALSE and leaves the reason in
     * eglGetError; discarding it hid failed presents behind a counter that
     * claimed the screen had been updated. */
    if (!qeglSwapBuffers(egl.dpy, egl.surf)) {
        r.ok = false;
        r.native = (unsigned long)qeglGetError();
    }
    return r;
}

static void egl_swap_interval(int val)
{
    if (!qeglSwapInterval(egl.dpy, val))
        print_error("eglSwapInterval");
}

static bool egl_probe(void)
{
    return os_access("libEGL.dll", X_OK) == 0;
}

/* Q2PRO-X 1.4 HDR-6A — gl_hdr_info diagnostic accessor (VID_HDR_CS_* bits
 * latched by the egl_try_display probe; 0 when no display is live). */
static unsigned egl_get_hdr_colorspace_caps(void)
{
    return egl.hdr_colorspace_caps;
}

/* Q2PRO-X 1.4 HDR-6B-pre — gl_hdr_info float-config diagnostic accessor.
 * Valid (returns true) only while a display is live. */
static bool egl_get_hdr_float_config_info(vid_hdr_float_config_info_t *out)
{
    if (!egl.dpy)
        return false;
    *out = egl.hdr_float;
    return true;
}

const vid_driver_t vid_win32egl = {
    .name = "win32egl",

    .probe = egl_probe,
    .init = egl_init,
    .shutdown = egl_shutdown,
    .pump_events = Win_PumpEvents,

    .get_mode_list = Win_GetModeList,
    .get_dpi_scale = Win_GetDpiScale,
    .set_mode = Win_SetMode,
    .update_gamma = Win_UpdateGamma,

    .get_proc_addr = egl_get_proc_addr,
    .swap_buffers = egl_swap_buffers,
    .swap_interval = egl_swap_interval,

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

    .get_hdr_colorspace_caps = egl_get_hdr_colorspace_caps,    /* HDR-6A */
    .get_hdr_float_config_info = egl_get_hdr_float_config_info, /* HDR-6B-pre */
};
