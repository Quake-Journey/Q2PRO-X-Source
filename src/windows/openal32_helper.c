/*
Q2PRO-X 1.6 Final HF1 - 32-bit audio helper (baseq2/q2pro-x/utils/q2pro-x-openal32.exe).

A separate x86 process started by the x64 client ONLY when the player selects
"System OpenAL (32-bit, via helper)".  It loads the 32-bit OpenAL router from
the Windows system folder (SysWOW64 under WOW64), owns the device, context and
every source/buffer/effect, and executes the client's command records in
order on ONE thread.  Real 3D sources and PCM buffers reach the driver; the
helper never mixes.  It reports state through the shared-memory mirror.

Built separately with gcc -m32 (tools/build_q2prox_openal32_helper.ps1);
imports only Windows system DLLs.  Its lifetime is owned by the client's
kill-on-close Job Object.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>

#define AL_NO_PROTOTYPES
#define ALC_NO_PROTOTYPES
#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include "../client/sound/qal_bridge_proto.h"

#ifndef ALC_HRTF_STATUS_SOFT
#define ALC_HRTF_STATUS_SOFT    0x1993
#endif
#ifndef ALC_OUTPUT_MODE_SOFT
#define ALC_OUTPUT_MODE_SOFT    0x19AC
#endif
#ifndef AL_NUM_RESAMPLERS_SOFT
#define AL_NUM_RESAMPLERS_SOFT  0x1210
#define AL_DEFAULT_RESAMPLER_SOFT 0x1211
#define AL_RESAMPLER_NAME_SOFT  0x1213
#endif

typedef ALCenum (ALC_APIENTRY *LPALCGETERROR_)(ALCdevice *);
typedef const ALchar *(AL_APIENTRY *LPALGETSTRINGI_)(ALenum, ALsizei);
typedef ALint (AL_APIENTRY *LPALGETINTEGER_)(ALenum);

static qalb_shared_t *sh;
static uint8_t *ring;
static HANDLE wake_event, reply_event;
static HMODULE lib;
static ALCdevice *dev;
static ALCcontext *ctx;
static LARGE_INTEGER qpf;
static FILE *dbg;
static bool trace_ops;  /* --trace-ops: log every executed record (qualification only) */
/* --fault <mode>: qualification-only failure injection.  Never passed by the
 * client unless the session-only al_bridge_test_fault is set. */
static enum { F_NONE, F_EXIT_BEFORE_READY, F_NEVER_READY, F_SLOW_READY, F_HANG, F_CRASH, F_STALE_REPLY, F_OPEN_FAIL,
              F_CLOSE_IPC, F_MALFORMED_REPLY } fault;
static int64_t fault_at_qpc;

/* ---- driver entry points ---- */
static LPALCOPENDEVICE          p_alcOpenDevice;
static LPALCCLOSEDEVICE         p_alcCloseDevice;
static LPALCCREATECONTEXT       p_alcCreateContext;
static LPALCDESTROYCONTEXT      p_alcDestroyContext;
static LPALCMAKECONTEXTCURRENT  p_alcMakeContextCurrent;
static LPALCGETINTEGERV         p_alcGetIntegerv;
static LPALCGETSTRING           p_alcGetString;
static LPALCISEXTENSIONPRESENT  p_alcIsExtensionPresent;
static LPALCGETERROR_           p_alcGetError;
static LPALGETERROR             p_alGetError;
static LPALGETSTRING            p_alGetString;
static LPALISEXTENSIONPRESENT   p_alIsExtensionPresent;
static LPALGETENUMVALUE         p_alGetEnumValue;
static LPALGETPROCADDRESS       p_alGetProcAddress;
static LPALGENSOURCES           p_alGenSources;
static LPALDELETESOURCES        p_alDeleteSources;
static LPALGENBUFFERS           p_alGenBuffers;
static LPALDELETEBUFFERS        p_alDeleteBuffers;
static LPALBUFFERDATA           p_alBufferData;
static LPALBUFFERIV             p_alBufferiv;
static LPALSOURCEF              p_alSourcef;
static LPALSOURCE3F             p_alSource3f;
static LPALSOURCEI              p_alSourcei;
static LPALSOURCE3I             p_alSource3i;
static LPALGETSOURCEI           p_alGetSourcei;
static LPALGETSOURCEF           p_alGetSourcef;
static LPALSOURCEPLAY           p_alSourcePlay;
static LPALSOURCESTOP           p_alSourceStop;
static LPALSOURCEPAUSE          p_alSourcePause;
static LPALSOURCEQUEUEBUFFERS   p_alSourceQueueBuffers;
static LPALSOURCEUNQUEUEBUFFERS p_alSourceUnqueueBuffers;
static LPALLISTENERF            p_alListenerf;
static LPALLISTENER3F           p_alListener3f;
static LPALLISTENERFV           p_alListenerfv;
static LPALDISTANCEMODEL        p_alDistanceModel;
static LPALENABLE               p_alEnable;
static LPALDISABLE              p_alDisable;
/* EFX, only after the functional probe */
static LPALGENFILTERS           p_alGenFilters;
static LPALDELETEFILTERS        p_alDeleteFilters;
static LPALFILTERI              p_alFilteri;
static LPALFILTERF              p_alFilterf;
static LPALGENEFFECTS           p_alGenEffects;
static LPALDELETEEFFECTS        p_alDeleteEffects;
static LPALEFFECTI              p_alEffecti;
static LPALEFFECTF              p_alEffectf;
static LPALEFFECTFV             p_alEffectfv;
static LPALGENAUXILIARYEFFECTSLOTS    p_alGenAuxiliaryEffectSlots;
static LPALDELETEAUXILIARYEFFECTSLOTS p_alDeleteAuxiliaryEffectSlots;
static LPALAUXILIARYEFFECTSLOTI p_alAuxiliaryEffectSloti;
static LPALAUXILIARYEFFECTSLOTF p_alAuxiliaryEffectSlotf;

/* ---- object maps: client index -> driver name ---- */
typedef struct {
    uint32_t    client;         /* full client name (generation check) */
    ALuint      drv;            /* 0 = not created / failed */
    bool        dead_play;      /* play failed or a dead buffer was attached */
    bool        active;         /* may be playing/paused: poll state */
    bool        fresh;          /* created since the last publication: reset its entry */
    /* queue: entries in client order */
    uint32_t    *q_buf;         /* client buffer names */
    uint8_t     *q_real;        /* 1 = in the driver queue */
    int32_t     *q_frames;
    int         q_head, q_count, q_cap;
    uint64_t    unq_cum, unq_frames_cum;
} hsrc_t;

typedef struct {
    uint32_t    client;
    ALuint      drv;
    bool        dead;
    int32_t     frames;
    uint8_t     *stage;         /* PCM being assembled from chunks */
    uint32_t    stage_size;
} hbuf_t;

typedef struct { uint32_t client; ALuint drv; } hfx_t;

static hsrc_t   srcs[QALB_MAX_SOURCES];
static hbuf_t   *bufs;          /* QALB_MAX_BUFFERS */
static hfx_t    filters[QALB_MAX_FX], effects[QALB_MAX_FX], slots[QALB_MAX_FX];
static ALenum   pending_error;  /* first driver error since the last GET_ERROR */
static int32_t  gain_gen_seen;
static uint32_t gain_source_seen;
static int64_t  last_gain_qpc;
static int64_t  cur_seq;
static int      cur_op;

/* ------------------------------------------------------------------ */

static int64_t now_qpc(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static int64_t qpc_us(int64_t d)
{
    return d * 1000000 / qpf.QuadPart;
}

static void dlog(const char *fmt, ...)
{
    if (!dbg)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(dbg, "%10.3f ", (double)now_qpc() * 1000.0 / (double)qpf.QuadPart);
    vfprintf(dbg, fmt, ap);
    va_end(ap);
    fputc('\n', dbg);
    fflush(dbg);
}

static void fatal(const char *why)
{
    snprintf(sh->fatal_reason, sizeof(sh->fatal_reason), "%s", why);
    qalb_store32(&sh->helper_state, QALB_HS_FATAL);
    SetEvent(reply_event);
    dlog("FATAL %s", why);
    ExitProcess(2);
}

static void utf8_from_wide(const WCHAR *w, char *out, int size)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, size, NULL, NULL))
        out[0] = 0;
    out[size - 1] = 0;
}

static void module_version(HMODULE mod, char *out, size_t size)
{
    out[0] = 0;
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));
    if (!res)
        return;
    DWORD len = SizeofResource(mod, res);
    HGLOBAL g = LoadResource(mod, res);
    const BYTE *p = g ? (const BYTE *)LockResource(g) : NULL;
    if (!p)
        return;
    for (DWORD i = 0; i + sizeof(VS_FIXEDFILEINFO) <= len; i += 4) {
        const VS_FIXEDFILEINFO *fi = (const VS_FIXEDFILEINFO *)(p + i);
        if (fi->dwSignature == 0xFEEF04BD) {
            snprintf(out, size, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                     HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
            return;
        }
    }
}

static uint32_t module_machine(HMODULE mod)
{
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)mod;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const BYTE *)mod + dos->e_lfanew);
    return nt->FileHeader.Machine;
}

/* ------------------------------------------------------------------ */
/* library */

#define BIND(dst, name) do { *(void **)&(dst) = (void *)GetProcAddress(lib, name); if (!(dst)) missing = name; } while (0)

static const char *load_library(void)
{
    WCHAR path[MAX_PATH * 2];
    if (sh->library[0]) {
        if (!MultiByteToWideChar(CP_UTF8, 0, sh->library, -1, path, MAX_PATH * 2))
            return "bad library path";
    } else {
        /* In a 32-bit process the system folder is redirected to SysWOW64,
         * so this is the 32-bit router; never the current directory/PATH. */
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n >= MAX_PATH)
            return "no system folder";
        wcscat(path, L"\\OpenAL32.dll");
    }
    lib = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!lib) {
        static char err[160];
        DWORD code = GetLastError();
        snprintf(err, sizeof(err), code == ERROR_MOD_NOT_FOUND ? "32-bit OpenAL32.dll is not installed" :
                 code == ERROR_BAD_EXE_FORMAT ? "OpenAL32.dll is not a 32-bit library" :
                 "cannot load 32-bit OpenAL32.dll (error %lu)", (unsigned long)code);
        return err;
    }
    const char *missing = NULL;
    BIND(p_alcOpenDevice, "alcOpenDevice");
    BIND(p_alcCloseDevice, "alcCloseDevice");
    BIND(p_alcCreateContext, "alcCreateContext");
    BIND(p_alcDestroyContext, "alcDestroyContext");
    BIND(p_alcMakeContextCurrent, "alcMakeContextCurrent");
    BIND(p_alcGetIntegerv, "alcGetIntegerv");
    BIND(p_alcGetString, "alcGetString");
    BIND(p_alcIsExtensionPresent, "alcIsExtensionPresent");
    BIND(p_alGetError, "alGetError");
    BIND(p_alGetString, "alGetString");
    BIND(p_alIsExtensionPresent, "alIsExtensionPresent");
    BIND(p_alGetEnumValue, "alGetEnumValue");
    BIND(p_alGetProcAddress, "alGetProcAddress");
    BIND(p_alGenSources, "alGenSources");
    BIND(p_alDeleteSources, "alDeleteSources");
    BIND(p_alGenBuffers, "alGenBuffers");
    BIND(p_alDeleteBuffers, "alDeleteBuffers");
    BIND(p_alBufferData, "alBufferData");
    BIND(p_alBufferiv, "alBufferiv");
    BIND(p_alSourcef, "alSourcef");
    BIND(p_alSource3f, "alSource3f");
    BIND(p_alSourcei, "alSourcei");
    BIND(p_alSource3i, "alSource3i");
    BIND(p_alGetSourcei, "alGetSourcei");
    BIND(p_alGetSourcef, "alGetSourcef");
    BIND(p_alSourcePlay, "alSourcePlay");
    BIND(p_alSourceStop, "alSourceStop");
    BIND(p_alSourcePause, "alSourcePause");
    BIND(p_alSourceQueueBuffers, "alSourceQueueBuffers");
    BIND(p_alSourceUnqueueBuffers, "alSourceUnqueueBuffers");
    BIND(p_alListenerf, "alListenerf");
    BIND(p_alListener3f, "alListener3f");
    BIND(p_alListenerfv, "alListenerfv");
    BIND(p_alDistanceModel, "alDistanceModel");
    BIND(p_alEnable, "alEnable");
    BIND(p_alDisable, "alDisable");
    if (missing) {
        static char err[160];
        snprintf(err, sizeof(err), "32-bit OpenAL32.dll lacks %s", missing);
        return err;
    }
    p_alcGetError = (LPALCGETERROR_)GetProcAddress(lib, "alcGetError");
    WCHAR mp[MAX_PATH * 2];
    if (GetModuleFileNameW(lib, mp, MAX_PATH * 2))
        utf8_from_wide(mp, sh->caps.module_path, sizeof(sh->caps.module_path));
    module_version(lib, sh->caps.module_version, sizeof(sh->caps.module_version));
    sh->caps.module_machine = module_machine(lib);
    return NULL;
}

/* Device names (review D1): a driver answers in UTF-8 (OpenAL Soft) or in the
 * system ANSI code page (the Creative router: "Динамики" on a Russian
 * Windows).  Everything published to the client is UTF-8; the raw name is
 * what the driver gets back. */
/* The SYSTEM ANSI code page.  Not CP_ACP: Q2PRO-X.exe declares UTF-8 as its
 * own code page in its manifest, so CP_ACP is UTF-8 in the client, while a
 * driver loaded in a process without that manifest (the 32-bit helper) answers
 * in the system page (Windows-1251 on a Russian Windows). */
static UINT system_acp(void)
{
    DWORD cp = 0;
    if (GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                        (LPWSTR)&cp, sizeof(cp) / sizeof(WCHAR)) && cp)
        return cp;
    return CP_ACP;
}

static void name_to_utf8(const char *raw, char *out, size_t size)
{
    WCHAR w[512];
    out[0] = 0;
    if (!raw)
        return;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, -1, w, 512) &&
        !MultiByteToWideChar(system_acp(), 0, raw, -1, w, 512)) {
        snprintf(out, size, "%s", raw);
        return;
    }
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)size, NULL, NULL))
        snprintf(out, size, "%s", raw);
    out[size - 1] = 0;
}

static char raw_devlist[QALB_MAX_DEVLIST];   /* the driver's own bytes, same order */

/* UTF-8 list -> the raw name the driver listed; NULL when it is not listed. */
static const char *raw_device_name(const char *utf8)
{
    char conv[512];
    for (const char *d = raw_devlist; *d; d += strlen(d) + 1) {
        name_to_utf8(d, conv, sizeof(conv));
        if (!strcmp(conv, utf8))
            return d;
    }
    return NULL;
}

static void copy_list(char *dst, size_t size, const char *list)
{
    size_t off = 0;
    memset(dst, 0, size);
    while (list && *list && off + 2 < size) {
        size_t n = strlen(list);
        if (off + n + 2 >= size)
            break;
        memcpy(dst + off, list, n);
        off += n + 1;
        list += n + 1;
    }
}

static void enumerate(void)
{
    const char *list = NULL, *def = NULL;
    if (p_alcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT")) {
        list = p_alcGetString(NULL, ALC_ALL_DEVICES_SPECIFIER);
        def = p_alcGetString(NULL, ALC_DEFAULT_ALL_DEVICES_SPECIFIER);
    }
    if (!list || !*list) {
        list = p_alcGetString(NULL, ALC_DEVICE_SPECIFIER);
        def = p_alcGetString(NULL, ALC_DEFAULT_DEVICE_SPECIFIER);
    }
    copy_list(raw_devlist, sizeof(raw_devlist), list);
    /* the published list: the same entries, as UTF-8 */
    char *out = sh->devlist;
    size_t off = 0;
    memset(sh->devlist, 0, sizeof(sh->devlist));
    for (const char *d = raw_devlist; *d; d += strlen(d) + 1) {
        char conv[512];
        name_to_utf8(d, conv, sizeof(conv));
        size_t n = strlen(conv);
        if (off + n + 2 >= sizeof(sh->devlist))
            break;
        memcpy(out + off, conv, n);
        off += n + 1;
    }
    name_to_utf8(def ? def : "", sh->default_device, sizeof(sh->default_device));
}

/* ------------------------------------------------------------------ */
/* device */

static void drop_objects(void)
{
    for (int i = 0; i < QALB_MAX_SOURCES; i++) {
        free(srcs[i].q_buf);
        free(srcs[i].q_real);
        free(srcs[i].q_frames);
    }
    memset(srcs, 0, sizeof(srcs));
    for (int i = 0; i < QALB_MAX_BUFFERS; i++)
        free(bufs[i].stage);
    memset(bufs, 0, sizeof(hbuf_t) * QALB_MAX_BUFFERS);
    memset(filters, 0, sizeof(filters));
    memset(effects, 0, sizeof(effects));
    memset(slots, 0, sizeof(slots));
    pending_error = 0;
}

static void close_device(void)
{
    if (ctx) {
        p_alcMakeContextCurrent(NULL);
        p_alcDestroyContext(ctx);   /* frees every source/buffer/effect */
        ctx = NULL;
    }
    if (dev) {
        p_alcCloseDevice(dev);
        dev = NULL;
    }
    drop_objects();
    p_alGenFilters = NULL;
    p_alGenEffects = NULL;
    p_alGenAuxiliaryEffectSlots = NULL;
}

static void report_drivers(void)
{
    static const WCHAR *const names[] = { L"ct_oal.dll", L"wrap_oal.dll", L"sens_oal.dll", L"nvopenal.dll", L"soft_oal.dll" };
    char *out = sh->caps.drivers;
    size_t size = sizeof(sh->caps.drivers);
    out[0] = 0;
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        HMODULE m = GetModuleHandleW(names[i]);
        if (!m || m == lib)
            continue;
        WCHAR w[MAX_PATH * 2];
        char p[300], v[32], line[360];
        if (!GetModuleFileNameW(m, w, MAX_PATH * 2))
            continue;
        utf8_from_wide(w, p, sizeof(p));
        module_version(m, v, sizeof(v));
        snprintf(line, sizeof(line), "%s%s [%s%s%s]", out[0] ? "; " : "", p,
                 module_machine(m) == IMAGE_FILE_MACHINE_I386 ? "x86" : "other", v[0] ? ", " : "", v);
        strncat(out, line, size - strlen(out) - 1);
    }
}

static void probe_efx(qalb_caps_t *c)
{
    c->ext_efx = p_alcIsExtensionPresent(dev, "ALC_EXT_EFX") ? 1 : 0;
    if (!c->ext_efx)
        return;
#define EFX(dst, name) (*(void **)&(dst) = p_alGetProcAddress(name))
    EFX(p_alGenFilters, "alGenFilters");
    EFX(p_alDeleteFilters, "alDeleteFilters");
    EFX(p_alFilteri, "alFilteri");
    EFX(p_alFilterf, "alFilterf");
    EFX(p_alGenEffects, "alGenEffects");
    EFX(p_alDeleteEffects, "alDeleteEffects");
    EFX(p_alEffecti, "alEffecti");
    EFX(p_alEffectf, "alEffectf");
    EFX(p_alEffectfv, "alEffectfv");
    EFX(p_alGenAuxiliaryEffectSlots, "alGenAuxiliaryEffectSlots");
    EFX(p_alDeleteAuxiliaryEffectSlots, "alDeleteAuxiliaryEffectSlots");
    EFX(p_alAuxiliaryEffectSloti, "alAuxiliaryEffectSloti");
    EFX(p_alAuxiliaryEffectSlotf, "alAuxiliaryEffectSlotf");
#undef EFX
    bool fx_fns = p_alGenEffects && p_alDeleteEffects && p_alEffecti && p_alEffectf && p_alEffectfv &&
                  p_alGenAuxiliaryEffectSlots && p_alDeleteAuxiliaryEffectSlots &&
                  p_alAuxiliaryEffectSloti && p_alAuxiliaryEffectSlotf;
    bool flt_fns = p_alGenFilters && p_alDeleteFilters && p_alFilteri && p_alFilterf;

    /* Functional probe: a presence flag is not proof (the X-Fi report showed
     * EFX=1 with an empty extension string). */
    p_alGetError();
    if (flt_fns) {
        ALuint f = 0;
        p_alGenFilters(1, &f);
        if (!p_alGetError() && f) {
            p_alFilteri(f, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
            c->efx_lowpass = p_alGetError() == AL_NO_ERROR;
            p_alDeleteFilters(1, &f);
        }
        p_alGetError();
    }
    if (fx_fns) {
        ALuint e = 0, s = 0;
        p_alGenEffects(1, &e);
        if (!p_alGetError() && e) {
            p_alEffecti(e, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
            c->efx_eaxreverb = p_alGetError() == AL_NO_ERROR;
            bool reverb = c->efx_eaxreverb;
            if (!reverb) {
                p_alEffecti(e, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
                reverb = p_alGetError() == AL_NO_ERROR;
            }
            p_alGenAuxiliaryEffectSlots(1, &s);
            bool slot_ok = !p_alGetError() && s;
            if (slot_ok)
                p_alDeleteAuxiliaryEffectSlots(1, &s);
            p_alDeleteEffects(1, &e);
            c->efx_ok = reverb && slot_ok;
        }
        p_alGetError();
    }
    if (!c->efx_lowpass) {
        p_alGenFilters = NULL;
        p_alDeleteFilters = NULL;
        p_alFilteri = NULL;
        p_alFilterf = NULL;
    }
    if (!c->efx_ok) {
        p_alGenEffects = NULL;
        p_alGenAuxiliaryEffectSlots = NULL;
    }
    ALCint sends = 0;
    p_alcGetIntegerv(dev, ALC_MAX_AUXILIARY_SENDS, 1, &sends);
    c->max_sends = sends;
}

static void probe_caps(qalb_caps_t *c)
{
    const char *s;
    s = p_alGetString(AL_VENDOR);     snprintf(c->vendor, sizeof(c->vendor), "%s", s ? s : "");
    s = p_alGetString(AL_RENDERER);   snprintf(c->renderer, sizeof(c->renderer), "%s", s ? s : "");
    s = p_alGetString(AL_VERSION);    snprintf(c->version, sizeof(c->version), "%s", s ? s : "");
    s = p_alGetString(AL_EXTENSIONS); snprintf(c->extensions, sizeof(c->extensions), "%s", s ? s : "");
    s = p_alcGetString(dev, ALC_EXTENSIONS); snprintf(c->alc_extensions, sizeof(c->alc_extensions), "%s", s ? s : "");
    s = NULL;
    if (p_alcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT"))
        s = p_alcGetString(dev, ALC_ALL_DEVICES_SPECIFIER);
    if (!s || !*s)
        s = p_alcGetString(dev, ALC_DEVICE_SPECIFIER);
    name_to_utf8(s ? s : "", c->device, sizeof(c->device));

    ALCint v = 0;
    p_alcGetIntegerv(dev, ALC_FREQUENCY, 1, &v);
    c->freq = v;
    c->ext_hrtf = p_alcIsExtensionPresent(dev, "ALC_SOFT_HRTF") ? 1 : 0;
    c->ext_output_mode = p_alcIsExtensionPresent(dev, "ALC_SOFT_output_mode") ? 1 : 0;
    c->hrtf_status = -1;
    if (c->ext_hrtf) {
        v = -1;
        p_alcGetIntegerv(dev, ALC_HRTF_STATUS_SOFT, 1, &v);
        c->hrtf_status = v;
    }
    if (c->ext_output_mode) {
        v = 0;
        p_alcGetIntegerv(dev, ALC_OUTPUT_MODE_SOFT, 1, &v);
        c->output_mode = v;
    }
    c->al_float32 = p_alIsExtensionPresent("AL_EXT_float32") ? 1 : 0;
    c->al_loop_points = p_alIsExtensionPresent("AL_SOFT_loop_points") ? 1 : 0;
    c->al_source_spatialize = p_alIsExtensionPresent("AL_SOFT_source_spatialize") ? 1 : 0;
    c->al_direct_channels = p_alIsExtensionPresent("AL_SOFT_direct_channels") ? 1 : 0;
    c->al_direct_channels_remix = p_alIsExtensionPresent("AL_SOFT_direct_channels_remix") ? 1 : 0;
    c->al_ext_offset = p_alIsExtensionPresent("AL_EXT_OFFSET") ? 1 : 0;
    c->al_linear_distance = p_alIsExtensionPresent("AL_EXT_LINEAR_DISTANCE") ? 1 : 0;
    c->al_source_resampler = 0;
    if (p_alIsExtensionPresent("AL_SOFT_source_resampler")) {
        LPALGETSTRINGI_ gsi = (LPALGETSTRINGI_)p_alGetProcAddress("alGetStringiSOFT");
        LPALGETINTEGER_ gi = (LPALGETINTEGER_)p_alGetProcAddress("alGetInteger");
        if (gsi && gi) {
            int n = gi(AL_NUM_RESAMPLERS_SOFT), d = gi(AL_DEFAULT_RESAMPLER_SOFT);
            if (n > 0 && d >= 0 && d < n) {
                c->al_source_resampler = 1;
                c->num_resamplers = n > QALB_MAX_RESAMPLERS ? QALB_MAX_RESAMPLERS : n;
                c->default_resampler = d < c->num_resamplers ? d : 0;
                for (int i = 0; i < c->num_resamplers; i++) {
                    const char *nm = gsi(AL_RESAMPLER_NAME_SOFT, i);
                    snprintf(c->resampler_names[i], sizeof(c->resampler_names[i]), "%s", nm ? nm : "?");
                }
            }
        }
    }
    c->enum_filter_lowpass = p_alGetEnumValue("AL_FILTER_LOWPASS");
    probe_efx(c);

    /* Silent functional probes the player's report needs (no playback). */
    p_alGetError();
    p_alDistanceModel(AL_LINEAR_DISTANCE_CLAMPED);
    c->probe_linear_distance_err = p_alGetError();
    p_alDistanceModel(AL_INVERSE_DISTANCE_CLAMPED);
    p_alGetError();
    ALuint src = 0;
    p_alGenSources(1, &src);
    if (!p_alGetError() && src) {
        ALint off = 0;
        p_alGetSourcei(src, AL_SAMPLE_OFFSET, &off);
        c->probe_offset_err = p_alGetError();
        p_alSourcef(src, AL_MAX_GAIN, 2.0f);
        c->probe_max_gain_err = p_alGetError();
        p_alDeleteSources(1, &src);
        p_alGetError();
    } else {
        c->probe_offset_err = c->probe_max_gain_err = -1;
    }
    report_drivers();
}

static void open_device(void)
{
    qalb_caps_t *c = &sh->caps;
    char module_path[260], module_version[32];
    uint32_t machine = c->module_machine;
    memcpy(module_path, c->module_path, sizeof(module_path));
    memcpy(module_version, c->module_version, sizeof(module_version));

    close_device();
    memset(c, 0, sizeof(*c));
    memcpy(c->module_path, module_path, sizeof(module_path));
    memcpy(c->module_version, module_version, sizeof(module_version));
    c->module_machine = machine;
    sh->open_ok = 0;
    sh->open_error[0] = 0;
    qalb_store32(&sh->helper_state, QALB_HS_OPENING);

    const char *want = sh->open_device[0] ? sh->open_device : NULL;
    const char *raw_want = want;
    if (want) {
        if (!raw_devlist[0])
            enumerate();
        const char *listed = raw_device_name(want);
        if (listed)
            raw_want = listed;      /* the driver's own spelling of the chosen name */
    }
    if (p_alcGetError)
        p_alcGetError(NULL);
    dev = fault == F_OPEN_FAIL ? NULL : p_alcOpenDevice(raw_want);
    if (fault == F_OPEN_FAIL)
        want = NULL;
    if (!dev && want) {
        dev = p_alcOpenDevice(NULL);
        if (dev) {
            c->device_fallback = 1;
            snprintf(c->requested_device, sizeof(c->requested_device), "%s", want);
        }
    }
    if (!dev) {
        snprintf(sh->open_error, sizeof(sh->open_error), "cannot open 32-bit device %s", want ? want : "(default)");
        goto fail;
    }
    ALCint major = 0, minor = 0;
    p_alcGetIntegerv(dev, ALC_MAJOR_VERSION, 1, &major);
    p_alcGetIntegerv(dev, ALC_MINOR_VERSION, 1, &minor);
    if (major < 1 || (major == 1 && minor < 1)) {
        snprintf(sh->open_error, sizeof(sh->open_error), "32-bit device reports OpenAL %d.%d, 1.1 required", major, minor);
        goto fail;
    }
    /* Only attributes the device supports are sent (HRTF/output mode are
     * OpenAL Soft extensions; the client listed them only if wanted). */
    ALCint attrs[12], n = 0;
    for (int i = 0; i < 10 && sh->open_attrs[i]; i += 2) {
        ALCint key = sh->open_attrs[i];
        if ((key == 0x1992 /* ALC_HRTF_SOFT */ && !p_alcIsExtensionPresent(dev, "ALC_SOFT_HRTF")) ||
            (key == ALC_OUTPUT_MODE_SOFT && !p_alcIsExtensionPresent(dev, "ALC_SOFT_output_mode")))
            continue;
        attrs[n++] = key;
        attrs[n++] = sh->open_attrs[i + 1];
    }
    attrs[n] = 0;
    ctx = p_alcCreateContext(dev, n ? attrs : NULL);
    if (!ctx && n) {
        ctx = p_alcCreateContext(dev, NULL);
        c->attrs_rejected = ctx != NULL;
    }
    if (!ctx) {
        snprintf(sh->open_error, sizeof(sh->open_error), "32-bit alcCreateContext failed");
        goto fail;
    }
    if (!p_alcMakeContextCurrent(ctx)) {
        snprintf(sh->open_error, sizeof(sh->open_error), "32-bit alcMakeContextCurrent failed");
        goto fail;
    }
    p_alGetError();
    probe_caps(c);
    sh->open_ok = 1;
    pending_error = 0;
    qalb_store32(&sh->helper_state, QALB_HS_READY);
    dlog("READY device=%s freq=%d efx=%d", c->device, c->freq, c->efx_ok);
    return;

fail:
    dlog("OPEN FAILED %s", sh->open_error);
    close_device();
    qalb_store32(&sh->helper_state, QALB_HS_IDLE);
}

/* ------------------------------------------------------------------ */
/* name maps */

static hsrc_t *src_of(uint32_t name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    if (!name || i >= QALB_MAX_SOURCES || srcs[i].client != name)
        return NULL;
    return &srcs[i];
}

static hbuf_t *buf_of(uint32_t name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    if (!name || i >= QALB_MAX_BUFFERS || bufs[i].client != name)
        return NULL;
    return &bufs[i];
}

static hfx_t *fx_of(hfx_t *table, uint32_t name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    if (!name || i >= QALB_MAX_FX || table[i].client != name)
        return NULL;
    return &table[i];
}

static ALuint drv_src(uint32_t n) { hsrc_t *s = src_of(n); return s ? s->drv : 0; }
static ALuint drv_buf(uint32_t n) { hbuf_t *b = buf_of(n); return b && !b->dead ? b->drv : 0; }
static ALuint drv_fx(hfx_t *t, uint32_t n) { hfx_t *f = fx_of(t, n); return f ? f->drv : 0; }

/* ------------------------------------------------------------------ */
/* errors */

static void record_error(ALenum e, uint32_t name, int32_t param)
{
    if (!pending_error)
        pending_error = e;
    sh->stats.driver_errors++;
    int32_t n = sh->error_count;
    qalb_errrec_t *r = &sh->errors[n % QALB_MAX_ERRORS];
    r->seq = cur_seq;
    r->op = cur_op;
    r->error = e;
    r->name = name;
    r->param = param;
    qalb_store32(&sh->error_count, n + 1);
    dlog("ERROR seq=%lld op=%d err=0x%x name=%08x param=0x%x", (long long)cur_seq, cur_op, e, name, param);
}

/* Returns the error raised by the last driver call (and records it). */
static ALenum check(uint32_t name, int32_t param)
{
    ALenum e = p_alGetError();
    if (e)
        record_error(e, name, param);
    return e;
}

/* ------------------------------------------------------------------ */
/* commands */

static void q_push(hsrc_t *s, uint32_t buf, bool real, int32_t frames)
{
    if (s->q_count == s->q_cap) {
        int cap = s->q_cap ? s->q_cap * 2 : 64;
        uint32_t *nb = malloc(cap * sizeof(*nb));
        uint8_t *nr = malloc(cap);
        int32_t *nf = malloc(cap * sizeof(*nf));
        if (!nb || !nr || !nf)
            fatal("out of memory (queue)");
        for (int k = 0; k < s->q_count; k++) {
            int j = (s->q_head + k) % (s->q_cap ? s->q_cap : 1);
            nb[k] = s->q_buf[j];
            nr[k] = s->q_real[j];
            nf[k] = s->q_frames[j];
        }
        free(s->q_buf);
        free(s->q_real);
        free(s->q_frames);
        s->q_buf = nb;
        s->q_real = nr;
        s->q_frames = nf;
        s->q_head = 0;
        s->q_cap = cap;
    }
    int j = (s->q_head + s->q_count) % s->q_cap;
    s->q_buf[j] = buf;
    s->q_real[j] = real;
    s->q_frames[j] = frames;
    s->q_count++;
}

static void gen_objects(int type, int count, const uint32_t *names)
{
    for (int k = 0; k < count; k++) {
        uint32_t name = names[k], i = QALB_NAME_INDEX(name);
        ALuint d = 0;
        switch (type) {
        case QALB_OBJ_SOURCE:
            if (i >= QALB_MAX_SOURCES)
                break;
            free(srcs[i].q_buf); free(srcs[i].q_real); free(srcs[i].q_frames);
            memset(&srcs[i], 0, sizeof(srcs[i]));
            p_alGenSources(1, &d);
            if (check(name, 0))
                d = 0;
            srcs[i].client = name;
            srcs[i].drv = d;
            srcs[i].fresh = true;   /* the mirror slot may hold a deleted predecessor */
            srcs[i].active = true;
            break;
        case QALB_OBJ_BUFFER:
            if (i >= QALB_MAX_BUFFERS)
                break;
            free(bufs[i].stage);
            memset(&bufs[i], 0, sizeof(bufs[i]));
            p_alGenBuffers(1, &d);
            if (check(name, 0))
                d = 0;
            bufs[i].client = name;
            bufs[i].drv = d;
            bufs[i].dead = d == 0;
            break;
        case QALB_OBJ_FILTER:
        case QALB_OBJ_EFFECT:
        case QALB_OBJ_SLOT: {
            hfx_t *t = type == QALB_OBJ_FILTER ? filters : type == QALB_OBJ_EFFECT ? effects : slots;
            if (i >= QALB_MAX_FX)
                break;
            if (type == QALB_OBJ_FILTER && p_alGenFilters) p_alGenFilters(1, &d);
            else if (type == QALB_OBJ_EFFECT && p_alGenEffects) p_alGenEffects(1, &d);
            else if (type == QALB_OBJ_SLOT && p_alGenAuxiliaryEffectSlots) p_alGenAuxiliaryEffectSlots(1, &d);
            if (check(name, type))
                d = 0;
            t[i].client = name;
            t[i].drv = d;
            break;
        }
        }
    }
}

static void delete_objects(int type, int count, const uint32_t *names)
{
    for (int k = 0; k < count; k++) {
        uint32_t name = names[k];
        switch (type) {
        case QALB_OBJ_SOURCE: {
            hsrc_t *s = src_of(name);
            if (!s)
                break;
            if (s->drv) {
                /* Deleting a playing source stops it (OpenAL 1.1); no extra
                 * calls the in-process path would not make. */
                p_alDeleteSources(1, &s->drv);
                check(name, 0);
            }
            free(s->q_buf); free(s->q_real); free(s->q_frames);
            memset(s, 0, sizeof(*s));
            break;
        }
        case QALB_OBJ_BUFFER: {
            hbuf_t *b = buf_of(name);
            if (!b)
                break;
            if (b->drv) {
                p_alDeleteBuffers(1, &b->drv);
                check(name, 0);
            }
            free(b->stage);
            memset(b, 0, sizeof(*b));
            break;
        }
        default: {
            hfx_t *t = type == QALB_OBJ_FILTER ? filters : type == QALB_OBJ_EFFECT ? effects : slots;
            hfx_t *f = fx_of(t, name);
            if (!f)
                break;
            if (f->drv) {
                if (type == QALB_OBJ_FILTER && p_alDeleteFilters) p_alDeleteFilters(1, &f->drv);
                else if (type == QALB_OBJ_EFFECT && p_alDeleteEffects) p_alDeleteEffects(1, &f->drv);
                else if (type == QALB_OBJ_SLOT && p_alDeleteAuxiliaryEffectSlots) p_alDeleteAuxiliaryEffectSlots(1, &f->drv);
                check(name, type);
            }
            memset(f, 0, sizeof(*f));
        }
        }
    }
}

/* Source integer properties that carry object names. */
static ALint translate_sourcei(int32_t param, ALint v, bool *dead)
{
    if (param == AL_BUFFER) {
        if (!v)
            return 0;
        hbuf_t *b = buf_of((uint32_t)v);
        if (!b || b->dead || !b->drv) {
            *dead = true;
            return 0;
        }
        return (ALint)b->drv;
    }
    if (param == AL_DIRECT_FILTER)
        return v ? (ALint)drv_fx(filters, (uint32_t)v) : 0;
    return v;
}

static void op_buffer_data(const qalb_cmd_t *c, const uint8_t *bytes, uint32_t len)
{
    hbuf_t *b = buf_of(c->name);
    if (!b)
        return;
    uint32_t total = (uint32_t)c->i[2], offset = (uint32_t)c->i[3];
    if (offset == 0) {
        free(b->stage);
        b->stage = total ? malloc(total) : NULL;
        b->stage_size = total;
        if (total && !b->stage) {
            b->dead = true;
            record_error(AL_OUT_OF_MEMORY, c->name, 0);
            return;
        }
    }
    if (!b->stage && total)
        return;     /* an earlier chunk failed */
    if (offset + len > b->stage_size) {
        record_error(AL_INVALID_VALUE, c->name, 0);
        free(b->stage);
        b->stage = NULL;
        b->dead = true;
        return;
    }
    if (len)
        memcpy(b->stage + offset, bytes, len);
    if (offset + len < total)
        return;
    if (b->drv) {
        p_alBufferData(b->drv, c->i[0], b->stage, (ALsizei)total, c->i[1]);
        if (check(c->name, c->i[0]))
            b->dead = true;
    } else {
        b->dead = true;
    }
    free(b->stage);
    b->stage = NULL;
}

static void op_queue(const qalb_cmd_t *c)
{
    hsrc_t *s = src_of(c->name);
    if (!s)
        return;
    hbuf_t *b = buf_of((uint32_t)c->i[0]);
    bool real = false;
    if (s->drv && b && !b->dead && b->drv) {
        p_alSourceQueueBuffers(s->drv, 1, &b->drv);
        real = check(c->name, c->i[0]) == AL_NO_ERROR;
    }
    /* A failed entry stays in order and reports processed (R6), so the
     * client's queue ledger and its asserts hold. */
    q_push(s, (uint32_t)c->i[0], real, c->i[1]);
    s->active = true;
}

static void op_unqueue(const qalb_cmd_t *c)
{
    hsrc_t *s = src_of(c->name);
    if (!s)
        return;
    int n = c->i[0];
    while (n-- > 0 && s->q_count > 0) {
        int j = s->q_head;
        if (s->q_real[j] && s->drv) {
            ALuint d = 0;
            p_alSourceUnqueueBuffers(s->drv, 1, &d);
            check(c->name, 0);
        }
        s->unq_cum++;
        s->unq_frames_cum += (uint64_t)(s->q_frames[j] > 0 ? s->q_frames[j] : 0);
        s->q_head = (s->q_head + 1) % s->q_cap;
        s->q_count--;
    }
}

static void execute(const qalb_rec_t *r)
{
    const qalb_cmd_t *c = (const qalb_cmd_t *)r;
    cur_seq = r->seq;
    cur_op = r->op;
    hsrc_t *s;
    ALuint d;

    if (dbg && trace_ops && r->op != QALB_OP_PAD)
        dlog("OP %lld op=%d name=%08x param=0x%x i=%d,%d,%d f=%.3f,%.3f,%.3f", (long long)r->seq, r->op,
             c->name, c->param, c->i[0], c->i[1], c->i[2], c->f[0], c->f[1], c->f[2]);

    switch (r->op) {
    case QALB_OP_PAD:
        return;
    case QALB_OP_GEN:
        gen_objects(c->i[0], c->i[1], (const uint32_t *)(c + 1));
        break;
    case QALB_OP_DELETE:
        delete_objects(c->i[0], c->i[1], (const uint32_t *)(c + 1));
        break;
    case QALB_OP_SOURCEF:
        if ((d = drv_src(c->name))) { p_alSourcef(d, c->param, c->f[0]); check(c->name, c->param); }
        break;
    case QALB_OP_SOURCE3F:
        if ((d = drv_src(c->name))) { p_alSource3f(d, c->param, c->f[0], c->f[1], c->f[2]); check(c->name, c->param); }
        break;
    case QALB_OP_SOURCEI:
        if ((s = src_of(c->name)) && s->drv) {
            bool dead = false;
            ALint v = translate_sourcei(c->param, c->i[0], &dead);
            if (c->param == AL_BUFFER) {
                /* attaching replaces any queue */
                s->q_count = 0;
                s->q_head = 0;
                s->dead_play = dead;
            }
            p_alSourcei(s->drv, c->param, v);
            if (check(c->name, c->param) && c->param == AL_BUFFER)
                s->dead_play = true;
        }
        break;
    case QALB_OP_SOURCE3I:
        if ((d = drv_src(c->name))) {
            ALint a = c->i[0], b = c->i[1], e = c->i[2];
            if (c->param == AL_AUXILIARY_SEND_FILTER) {
                a = a ? (ALint)drv_fx(slots, (uint32_t)a) : 0;
                e = e ? (ALint)drv_fx(filters, (uint32_t)e) : 0;
            }
            p_alSource3i(d, c->param, a, b, e);
            check(c->name, c->param);
        }
        break;
    case QALB_OP_LISTENERF:
        p_alListenerf(c->param, c->f[0]); check(0, c->param);
        break;
    case QALB_OP_LISTENER3F:
        p_alListener3f(c->param, c->f[0], c->f[1], c->f[2]); check(0, c->param);
        break;
    case QALB_OP_LISTENERFV:
        p_alListenerfv(c->param, c->f); check(0, c->param);
        break;
    case QALB_OP_PLAY:
        if ((s = src_of(c->name))) {
            if (!s->drv || s->dead_play) {
                s->dead_play = true;
                break;
            }
            p_alSourcePlay(s->drv);
            if (check(c->name, 0))
                s->dead_play = true;
            s->active = true;
        }
        break;
    case QALB_OP_STOP:
        if ((s = src_of(c->name))) {
            if (s->drv) { p_alSourceStop(s->drv); check(c->name, 0); }
            s->dead_play = false;
            s->active = true;   /* poll once more for the processed count */
        }
        break;
    case QALB_OP_PAUSE:
        if ((d = drv_src(c->name))) { p_alSourcePause(d); check(c->name, 0); }
        break;
    case QALB_OP_QUEUE:
        op_queue(c);
        break;
    case QALB_OP_UNQUEUE:
        op_unqueue(c);
        break;
    case QALB_OP_BUFFER_DATA:
        op_buffer_data(c, (const uint8_t *)(c + 1), r->size - (uint32_t)sizeof(*c) >= (uint32_t)c->param ? (uint32_t)c->param : 0);
        break;
    case QALB_OP_BUFFERIV:
        if ((d = drv_buf(c->name))) { ALint v[2] = { c->i[0], c->i[1] }; p_alBufferiv(d, c->param, v); check(c->name, c->param); }
        break;
    case QALB_OP_DISTANCE_MODEL:
        p_alDistanceModel(c->i[0]); check(0, c->i[0]);
        break;
    case QALB_OP_ENABLE:
        p_alEnable(c->i[0]); check(0, c->i[0]);
        break;
    case QALB_OP_DISABLE:
        p_alDisable(c->i[0]); check(0, c->i[0]);
        break;
    case QALB_OP_FILTERI:
        if (p_alFilteri && (d = drv_fx(filters, c->name))) { p_alFilteri(d, c->param, c->i[0]); check(c->name, c->param); }
        break;
    case QALB_OP_FILTERF:
        if (p_alFilterf && (d = drv_fx(filters, c->name))) { p_alFilterf(d, c->param, c->f[0]); check(c->name, c->param); }
        break;
    case QALB_OP_EFFECTI:
        if (p_alEffecti && (d = drv_fx(effects, c->name))) { p_alEffecti(d, c->param, c->i[0]); check(c->name, c->param); }
        break;
    case QALB_OP_EFFECTF:
        if (p_alEffectf && (d = drv_fx(effects, c->name))) { p_alEffectf(d, c->param, c->f[0]); check(c->name, c->param); }
        break;
    case QALB_OP_EFFECTFV:
        if (p_alEffectfv && (d = drv_fx(effects, c->name))) { p_alEffectfv(d, c->param, c->f); check(c->name, c->param); }
        break;
    case QALB_OP_SLOTI:
        if (p_alAuxiliaryEffectSloti && (d = drv_fx(slots, c->name))) {
            ALint v = c->i[0];
            if (c->param == AL_EFFECTSLOT_EFFECT)
                v = v ? (ALint)drv_fx(effects, (uint32_t)v) : 0;
            p_alAuxiliaryEffectSloti(d, c->param, v);
            check(c->name, c->param);
        }
        break;
    case QALB_OP_SLOTF:
        if (p_alAuxiliaryEffectSlotf && (d = drv_fx(slots, c->name))) { p_alAuxiliaryEffectSlotf(d, c->param, c->f[0]); check(c->name, c->param); }
        break;
    case QALB_OP_COPY_OFFSET: {
        ALuint from = drv_src(c->name), to = drv_src((uint32_t)c->i[0]);
        if (from && to) {
            ALfloat off = 0;
            p_alGetSourcef(from, AL_SAMPLE_OFFSET, &off);
            p_alSourcef(to, AL_SAMPLE_OFFSET, off);
            check(c->name, AL_SAMPLE_OFFSET);
        }
        break;
    }
    case QALB_OP_GET_ERROR:
        sh->reply_value = pending_error;
        if (pending_error)
            sh->stats.errors_returned++;
        pending_error = 0;
        /* stale_reply (qualification): answer with an older sequence once the
         * device has been running for a while; the client must time out. */
        if (fault == F_STALE_REPLY && fault_at_qpc && now_qpc() > fault_at_qpc) {
            qalb_store64(&sh->reply_seq, r->seq - 1000000);
            SetEvent(reply_event);
            break;
        }
        /* malformed_reply (qualification): a sequence the client never sent. */
        if (fault == F_MALFORMED_REPLY && fault_at_qpc && now_qpc() > fault_at_qpc) {
            sh->reply_value = 0x7fff1234;
            qalb_store64(&sh->reply_seq, r->seq + 1000000);
            SetEvent(reply_event);
            break;
        }
        qalb_store64(&sh->reply_seq, r->seq);
        SetEvent(reply_event);
        break;
    case QALB_OP_CLOSE_DEVICE:
        close_device();
        qalb_store32(&sh->helper_state, QALB_HS_IDLE);
        break;
    default:
        record_error(AL_INVALID_OPERATION, c->name, r->op);
        break;
    }
}

static void latency(const qalb_rec_t *r, int64_t now)
{
    if (r->op == QALB_OP_PAD || !r->qpc)
        return;
    int64_t us = qpc_us(now - r->qpc);
    static const int64_t edges[QALB_LAT_BUCKETS - 1] = { 250, 500, 1000, 2000, 3000, 5000, 7500, 10000, 15000, 20000, 50000 };
    int b = 0;
    while (b < QALB_LAT_BUCKETS - 1 && us >= edges[b])
        b++;
    sh->stats.lat_hist[b]++;
    sh->stats.lat_count++;
    sh->stats.lat_sum_us += us;
    if (us > sh->stats.lat_max_us)
        sh->stats.lat_max_us = us;
}

/* Executes every complete record in the ring. */
static int drain(void)
{
    int64_t w = qalb_load64(&sh->ring_write);
    int64_t rd = sh->ring_read;
    int n = 0;
    while (rd < w) {
        uint32_t off = (uint32_t)(rd % QALB_RING_BYTES);
        if (QALB_RING_BYTES - off < sizeof(qalb_rec_t)) {
            rd += QALB_RING_BYTES - off;    /* tail too short for a record: implicit wrap */
            qalb_store64(&sh->ring_read, rd);
            continue;
        }
        const qalb_rec_t *r = (const qalb_rec_t *)(ring + off);
        if (r->size < sizeof(qalb_rec_t) || (r->size & 7) || r->size > QALB_RING_BYTES - off || r->op >= QALB_OP_COUNT)
            fatal("malformed command record");
        latency(r, now_qpc());
        execute(r);
        rd += r->size;
        if (r->op != QALB_OP_PAD)
            qalb_store64(&sh->applied_seq, r->seq);
        qalb_store64(&sh->ring_read, rd);
        n++;
        sh->stats.commands++;
        if (r->op == QALB_OP_CLOSE_DEVICE)
            break;  /* the open request, if any, is handled by the main loop */
    }
    if (n)
        sh->stats.batches++;
    return n;
}

static void apply_gain(void)
{
    int32_t g = qalb_load32(&sh->gain_gen);
    int64_t slot = qalb_load64(&sh->gain_slot);
    uint32_t name = (uint32_t)((uint64_t)slot >> 32);
    if (g == gain_gen_seen && name == gain_source_seen)
        return;
    ALuint d = drv_src(name);
    if (!d)
        return;     /* not created yet: retried after the next batch */
    uint32_t bits = (uint32_t)slot;
    float v;
    memcpy(&v, &bits, sizeof(v));
    gain_gen_seen = g;
    gain_source_seen = name;
    p_alSourcef(d, AL_GAIN, v);
    p_alGetError();
    if (trace_ops)
        dlog("GAIN %.4f gen %d", v, g);    /* D2 oracle: what was applied, when */
    int64_t now = now_qpc();
    if (last_gain_qpc) {
        int64_t gap = qpc_us(now - last_gain_qpc);
        if (gap > sh->stats.gain_max_gap_us)
            sh->stats.gain_max_gap_us = gap;
    }
    last_gain_qpc = now;
    sh->stats.gain_applied++;
}

/* Processed entries at the queue head: failed entries are free, real ones
 * consume the driver's processed count. */
static uint64_t processed_avail(hsrc_t *s)
{
    ALint drv_processed = 0;
    if (s->drv)
        p_alGetSourcei(s->drv, AL_BUFFERS_PROCESSED, &drv_processed);
    uint64_t n = 0;
    for (int k = 0; k < s->q_count; k++) {
        int j = (s->q_head + k) % s->q_cap;
        if (!s->q_real[j]) { n++; continue; }
        if (drv_processed <= 0)
            break;
        drv_processed--;
        n++;
    }
    return n;
}

static void publish(void)
{
    int32_t lock = sh->mirror_lock;
    qalb_store32(&sh->mirror_lock, lock + 1);
    for (int i = 0; i < QALB_MAX_SOURCES; i++) {
        hsrc_t *s = &srcs[i];
        qalb_srcmirror_t *m = &sh->src[i];
        if (!s->client) {
            if (m->name)
                memset(m, 0, sizeof(*m));
            continue;
        }
        m->name = s->client;
        if (s->fresh) {
            m->state = AL_INITIAL;
            m->processed_cum = 0;
            m->played_frames_cum = 0;
            s->fresh = false;
        }
        if (!s->active && !s->dead_play && !s->q_count)
            continue;   /* idle: last published state stands */
        ALint state = AL_STOPPED;
        if (s->dead_play || !s->drv) {
            state = AL_STOPPED;
        } else {
            p_alGetSourcei(s->drv, AL_SOURCE_STATE, &state);
        }
        m->state = state;
        if (s->q_count || s->unq_cum) {
            ALint off = 0;
            if (s->drv && state != AL_STOPPED && state != AL_INITIAL)
                p_alGetSourcei(s->drv, AL_SAMPLE_OFFSET, &off);
            m->processed_cum = s->unq_cum + processed_avail(s);
            m->played_frames_cum = s->unq_frames_cum + (uint64_t)(off > 0 ? off : 0);
        }
        if (state == AL_STOPPED || state == AL_INITIAL)
            s->active = s->q_count != 0 && state != AL_STOPPED;
    }
    p_alGetError();
    sh->mirror_seq = sh->applied_seq;
    sh->mirror_qpc = now_qpc();
    qalb_store32(&sh->mirror_lock, lock + 2);
    sh->stats.publishes++;
}

/* ------------------------------------------------------------------ */

static uintptr_t arg_handle(int argc, wchar_t **argv, const wchar_t *name)
{
    for (int i = 1; i + 1 < argc; i++)
        if (!wcscmp(argv[i], name))
            return (uintptr_t)_wcstoui64(argv[i + 1], NULL, 10);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc == 2 && !wcscmp(argv[1], L"--self-report")) {
        /* Build gate: the protocol this helper speaks.  Opens no shared
         * memory, loads no OpenAL, touches no device. */
        char line[256];
        qalb_identity(line, sizeof(line));
        printf("%s\n", line);
        return 0;
    }
    HANDLE map = (HANDLE)arg_handle(argc, argv, L"--shm");
    wake_event = (HANDLE)arg_handle(argc, argv, L"--wake");
    reply_event = (HANDLE)arg_handle(argc, argv, L"--reply");
    if (!map || !wake_event || !reply_event)
        return 1;
    sh = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!sh)
        return 1;
    QueryPerformanceFrequency(&qpf);
    ring = QALB_RING_PTR(sh);

    uint32_t layout[8];
    qalb_layout(layout);
    if (sh->magic != QALB_MAGIC || sh->version != QALB_PROTO_VERSION)
        fatal("protocol version mismatch");
    if (sh->total_size != QALB_SHARED_BYTES || sh->ring_size != QALB_RING_BYTES ||
        memcmp(layout, sh->layout, sizeof(layout)))
        fatal("shared memory layout mismatch");

    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--fault") && i + 1 < argc) {
            const wchar_t *f = argv[i + 1];
            fault = !wcscmp(f, L"exit_before_ready") ? F_EXIT_BEFORE_READY :
                    !wcscmp(f, L"never_ready") ? F_NEVER_READY :
                    !wcscmp(f, L"slow_ready") ? F_SLOW_READY :
                    !wcscmp(f, L"hang") ? F_HANG :
                    !wcscmp(f, L"crash") ? F_CRASH :
                    !wcscmp(f, L"stale_reply") ? F_STALE_REPLY :
                    !wcscmp(f, L"open_fail") ? F_OPEN_FAIL :
                    !wcscmp(f, L"close_ipc") ? F_CLOSE_IPC :
                    !wcscmp(f, L"malformed_reply") ? F_MALFORMED_REPLY : F_NONE;
        }
        if (!wcscmp(argv[i], L"--debug-log") && i + 1 < argc)
            dbg = _wfopen(argv[i + 1], L"a");
        if (!wcscmp(argv[i], L"--trace-ops"))
            trace_ops = true;
    }

    bufs = calloc(QALB_MAX_BUFFERS, sizeof(hbuf_t));
    if (!bufs)
        fatal("out of memory");
    timeBeginPeriod(1);

    if (fault == F_EXIT_BEFORE_READY)
        ExitProcess(7);
    if (fault == F_NEVER_READY)
        Sleep(INFINITE);
    if (fault == F_SLOW_READY)
        Sleep(4000);    /* HF1 round 5: a start that takes many game frames (start timeout 5 s) */
    sh->helper_pid = (int32_t)GetCurrentProcessId();
    sh->helper_machine = sizeof(void *) == 4 ? IMAGE_FILE_MACHINE_I386 : 0;
    const char *err = load_library();
    if (err)
        fatal(err);
    enumerate();
    qalb_store32(&sh->helper_state, QALB_HS_HELLO);
    SetEvent(reply_event);
    dlog("HELLO pid=%lu module=%s", GetCurrentProcessId(), sh->caps.module_path);

    int32_t open_seen = 0, enum_seen = qalb_load32(&sh->enum_request);
    qalb_store32(&sh->enum_done, enum_seen);

    for (;;) {
        int32_t ms = qalb_load32(&sh->update_ms);
        if (ms < 1) ms = 1;
        if (ms > 10) ms = 10;
        WaitForSingleObject(wake_event, (DWORD)ms);
        sh->stats.wakeups++;
        qalb_store32(&sh->heartbeat, sh->heartbeat + 1);

        int32_t er = qalb_load32(&sh->enum_request);
        if (er != enum_seen) {
            enumerate();
            enum_seen = er;
            qalb_store32(&sh->enum_done, er);
            SetEvent(reply_event);
        }

        bool drained = drain() > 0;

        /* An open request is handled only once the ring before it has been
         * applied (a CLOSE_DEVICE precedes every reopen). */
        int32_t orq = qalb_load32(&sh->open_request);
        if (orq != open_seen && qalb_load64(&sh->ring_read) == qalb_load64(&sh->ring_write)) {
            open_seen = orq;
            open_device();
            qalb_store32(&sh->open_done, orq);
            SetEvent(reply_event);
            continue;
        }

        if (ctx && fault && !fault_at_qpc)
            fault_at_qpc = now_qpc() + 3 * qpf.QuadPart;    // faults fire 3 s after READY
        if (ctx && fault_at_qpc && now_qpc() > fault_at_qpc) {
            if (fault == F_HANG)
                Sleep(INFINITE);                        // stops reading and beating
            if (fault == F_CRASH)
                *(volatile int *)0 = 1;                 // access violation
            if (fault == F_CLOSE_IPC) {
                /* closes its side of the exchange and stays alive */
                HANDLE events[2] = { wake_event, reply_event };
                UnmapViewOfFile((void *)sh);
                CloseHandle(events[0]);
                CloseHandle(events[1]);
                Sleep(INFINITE);
            }
        }
        if (ctx) {
            apply_gain();
            publish();
            if (drained)
                SetEvent(reply_event);
        }
        qalb_store32(&sh->heartbeat, sh->heartbeat + 1);
    }
}
