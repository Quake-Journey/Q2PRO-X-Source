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

/*
 * Q2PRO-X 1.6 Final HF1 - OpenAL provider selection.
 *
 * A provider counts as working only after its required exports, an opened
 * device that reports OpenAL 1.1, a current context AND the caller's minimum
 * source allocation all succeeded.  Every failed candidate is released
 * completely before the next one is tried.  The 1.6 Final loader stopped at
 * the first DLL that loaded and asked for the ALC version without a device;
 * the Creative/NVIDIA router answers 0.0 there and 1.1 once a device is open,
 * so the router was rejected before it was ever tried.
 *
 * al_provider: 0 Auto (bundled Soft, a local OpenAL32.dll, the Windows
 * router, then the caller's non-OpenAL fallback), 1 bundled Soft only,
 * 2 Windows router only, 3 the optional 32-bit audio helper.  Auto never
 * selects the helper.  Every DLL is loaded by full path.
 */

#include "shared/shared.h"
#include "system/system.h"
#include "common/cvar.h"
#include "common/common.h"
#include "common/files.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <AL/alc.h>

#define QALAPI
#include "qal.h"
#include "qal_bridge.h"

// Fallback defines for older headers.
#ifndef ALC_SOFT_output_mode
#define ALC_OUTPUT_MODE_SOFT    0x19AC
#define ALC_STEREO_BASIC_SOFT   0x19AE
#define ALC_STEREO_UHJ_SOFT     0x19AF
#define ALC_STEREO_HRTF_SOFT    0x19B2
#endif

#ifndef ALC_HRTF_STATUS_SOFT
#define ALC_HRTF_STATUS_SOFT    0x1993
#endif

typedef ALCenum (ALC_APIENTRY *LPALCGETERROR_)(ALCdevice *device);

static LPALCCLOSEDEVICE qalcCloseDevice;
static LPALCCREATECONTEXT qalcCreateContext;
static LPALCGETINTEGERV qalcGetIntegerv;
static LPALCGETSTRING qalcGetString;
static LPALCDESTROYCONTEXT qalcDestroyContext;
static LPALCISEXTENSIONPRESENT qalcIsExtensionPresent;
static LPALCMAKECONTEXTCURRENT qalcMakeContextCurrent;
static LPALCOPENDEVICE qalcOpenDevice;
static LPALCGETERROR_ qalcGetError;     // optional: used only to clear stale errors

LPALCCAPTUREOPENDEVICE  qalcCaptureOpenDevice;
LPALCCAPTURECLOSEDEVICE qalcCaptureCloseDevice;
LPALCCAPTURESTART       qalcCaptureStart;
LPALCCAPTURESTOP        qalcCaptureStop;
LPALCCAPTURESAMPLES     qalcCaptureSamples;
bool qal_capture_available;

typedef struct {
    const char *name;
    void *dest;
} alfunction_t;

typedef struct {
    const char *extension;
    const alfunction_t *functions;
} alsection_t;

#define QALC_FN(x)  { "alc"#x, &qalc##x }
#define QAL_FN(x)   { "al"#x, &qal##x }

static const alsection_t sections[] = {
    {
        .functions = (const alfunction_t []) {
            QALC_FN(CloseDevice),
            QALC_FN(CreateContext),
            QALC_FN(DestroyContext),
            QALC_FN(GetIntegerv),
            QALC_FN(GetString),
            QALC_FN(IsExtensionPresent),
            QALC_FN(MakeContextCurrent),
            QALC_FN(OpenDevice),
            QAL_FN(BufferData),
            QAL_FN(Bufferiv),
            QAL_FN(DeleteBuffers),
            QAL_FN(DeleteSources),
            QAL_FN(Disable),
            QAL_FN(DistanceModel),
            QAL_FN(Enable),
            QAL_FN(GenBuffers),
            QAL_FN(GenSources),
            QAL_FN(GetEnumValue),
            QAL_FN(GetError),
            QAL_FN(GetProcAddress),
            QAL_FN(GetSourcef),
            QAL_FN(GetSourcei),
            QAL_FN(GetString),
            QAL_FN(IsExtensionPresent),
            QAL_FN(Listener3f),
            QAL_FN(Listenerf),
            QAL_FN(Listenerfv),
            QAL_FN(Source3f),
            QAL_FN(SourcePause),
            QAL_FN(SourcePlay),
            QAL_FN(SourceQueueBuffers),
            QAL_FN(SourceStop),
            QAL_FN(SourceUnqueueBuffers),
            QAL_FN(Sourcef),
            QAL_FN(Sourcei),
            QAL_FN(Source3i),
            { NULL }
        }
    },
    {
        .extension = "ALC_EXT_EFX",
        .functions = (const alfunction_t []) {
            QAL_FN(DeleteFilters),
            QAL_FN(Filterf),
            QAL_FN(Filteri),
            QAL_FN(GenFilters),
            QAL_FN(GenEffects),
            QAL_FN(DeleteEffects),
            QAL_FN(Effecti),
            QAL_FN(Effectf),
            QAL_FN(Effectfv),
            QAL_FN(GenAuxiliaryEffectSlots),
            QAL_FN(DeleteAuxiliaryEffectSlots),
            QAL_FN(AuxiliaryEffectSloti),
            QAL_FN(AuxiliaryEffectSlotf),
            { NULL }
        }
    },
};

bool qal_efx_reverb;
int  qal_max_sends;
bool qal_source_resampler;
int  qal_num_resamplers;
int  qal_default_resampler;

// Exported binaural runtime state for al_binaural_info.
bool qal_hrtf_ext;          // ALC_SOFT_HRTF supported
bool qal_soft_config;
bool qal_output_mode_ext;   // ALC_SOFT_output_mode supported
int  qal_hrtf_status;       // ALC_HRTF_STATUS_SOFT value (-1 = unavailable)
int  qal_output_mode;       // ALC_OUTPUT_MODE_SOFT value (0 = unavailable)

static cvar_t   *al_device;
static cvar_t   *al_hrtf;
static cvar_t   *al_binaural;
static cvar_t   *al_binaural_encoding;
static cvar_t   *al_provider;
static cvar_t   *al_bridge_on;      // HF1 round 7: the switch on the 32-bit page
static cvar_t   *al_test_library;
/* HF1 round 7: the 64-bit choice (0..2) to return to when the 32-bit switch
 * is turned off; Automatic when the session started with 32-bit sound. */
static int       qal_last_64bit_provider = -1;

static void *handle;
static ALCdevice *device;
static ALCcontext *context;

/* ---------------------------------------------------------------------
   Selection state, kept for the status row, soundinfo and the report
   --------------------------------------------------------------------- */

#define QAL_MAX_CANDIDATES  8

typedef struct {
    qal_kind_t  kind;
    char        path[MAX_OSPATH];   // UTF-8 full path (Windows) or soname
    bool        optional;           // absent file is not a failure (local router)
} qal_candidate_t;

static qal_active_t     qal_active;
static qal_selection_t  qal_sel;
static int              qal_last_result = QAL_RESULT_FAIL;
static int              qal_applied_provider = -1;      // al_provider of the running backend
static char             qal_applied_device[256];        // its requested device name
static bool             qal_bridge_latched;             // bridge failed this session
static char             qal_bridge_latch_reason[256];

/* Capture is bound separately from playback (HF1 D4): the saved microphone
 * name comes from bundled OpenAL Soft's list, so capture always opens through
 * bundled Soft when it can be loaded; a native system provider serves capture
 * itself only when bundled Soft is missing; the 32-bit helper never does. */
static struct {
    void                    *handle;    // own reference to the capture library
    LPALCGETSTRING          getString;
    LPALCGETINTEGERV        getIntegerv;
    char                    origin[48];
} qal_cap;

const char *QAL_KindName(qal_kind_t kind)
{
    switch (kind) {
    case QAL_KIND_SOFT:     return "OpenAL Soft (bundled, 64-bit)";
    case QAL_KIND_LOCAL:    return "OpenAL32.dll next to the game (64-bit)";
    case QAL_KIND_SYSTEM:   return "System OpenAL (64-bit)";
    case QAL_KIND_TEST:     return "Developer test library";
    case QAL_KIND_BRIDGE:   return "System OpenAL (32-bit, via helper)";
    default:                return "none";
    }
}

const char *QAL_ProviderName(int provider)
{
    switch (provider) {
    case 0:  return "Auto (64-bit sound)";
    case 1:  return "OpenAL Soft (64-bit)";
    case 2:  return "System OpenAL (64-bit)";
    case 3:  return "System OpenAL (32-bit, via helper)";
    default: return "?";
    }
}

/* ---------------------------------------------------------------------
   Windows path / module helpers
   --------------------------------------------------------------------- */

#ifdef _WIN32
static void qal_utf8(const WCHAR *w, char *out, size_t size)
{
    if (!size)
        return;
    out[0] = 0;
    if (w && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)size, NULL, NULL) <= 0)
        out[0] = 0;
    out[size - 1] = 0;
}

static bool qal_wide(const char *s, WCHAR *out, size_t count)
{
    if (!count)
        return false;
    out[0] = 0;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, out, (int)count) > 0;
}

/* Device names (review D1): OpenAL Soft answers UTF-8, the Creative/NVIDIA
 * router the system ANSI code page.  Menus, cvars and the console see UTF-8;
 * the driver gets its own bytes back. */
/* The SYSTEM ANSI code page.  Not CP_ACP: Q2PRO-X.exe declares UTF-8 as its
 * own code page in its manifest, so CP_ACP is UTF-8 in the client, while a
 * driver loaded in a process without that manifest (the 32-bit helper) answers
 * in the system page (Windows-1251 on a Russian Windows). */
static UINT qal_system_acp(void)
{
    DWORD cp = 0;
    if (GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                        (LPWSTR)&cp, sizeof(cp) / sizeof(WCHAR)) && cp)
        return cp;
    return CP_ACP;
}

static void qal_name_utf8(const char *raw, char *out, size_t size)
{
    WCHAR w[512];
    out[0] = 0;
    if (!raw)
        return;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, -1, w, 512) &&
        !MultiByteToWideChar(qal_system_acp(), 0, raw, -1, w, 512)) {
        Q_strlcpy(out, raw, size);
        return;
    }
    qal_utf8(w, out, size);
    if (!out[0])
        Q_strlcpy(out, raw, size);
}

static bool qal_exe_dir(char *out, size_t size)
{
    WCHAR w[MAX_PATH * 2];
    DWORD len = GetModuleFileNameW(NULL, w, q_countof(w));
    if (!len || len >= q_countof(w))
        return false;
    WCHAR *slash = wcsrchr(w, L'\\');
    if (!slash)
        return false;
    slash[1] = 0;
    qal_utf8(w, out, size);
    return out[0] != 0;
}

static bool qal_system_dir(char *out, size_t size)
{
    WCHAR w[MAX_PATH * 2];
    UINT len = GetSystemDirectoryW(w, q_countof(w) - 2);
    if (!len || len >= q_countof(w) - 2)
        return false;
    if (w[len - 1] != L'\\') {
        w[len] = L'\\';
        w[len + 1] = 0;
    }
    qal_utf8(w, out, size);
    return out[0] != 0;
}

static unsigned qal_module_machine(HMODULE mod)
{
    const BYTE *base = (const BYTE *)mod;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
    return nt->FileHeader.Machine;
}

/* File version from the module's own VS_VERSIONINFO resource; no version.dll
 * dependency.  The fixed block follows the 0xFEEF04BD signature. */
static void qal_module_version(HMODULE mod, char *out, size_t size)
{
    out[0] = 0;
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));
    if (!res)
        return;
    DWORD len = SizeofResource(mod, res);
    HGLOBAL g = LoadResource(mod, res);
    const BYTE *p = g ? (const BYTE *)LockResource(g) : NULL;
    if (!p || len < 64)
        return;
    for (DWORD i = 0; i + sizeof(VS_FIXEDFILEINFO) <= len; i += 4) {
        const VS_FIXEDFILEINFO *fi = (const VS_FIXEDFILEINFO *)(p + i);
        if (fi->dwSignature == 0xFEEF04BD) {
            Q_snprintf(out, size, "%u.%u.%u.%u",
                       HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                       HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
            return;
        }
    }
}

static const char *qal_machine_name(unsigned machine)
{
    switch (machine) {
    case IMAGE_FILE_MACHINE_AMD64:  return "x64";
    case IMAGE_FILE_MACHINE_I386:   return "x86";
    case 0:                         return "?";
    default:                        return "other";
    }
}

static void *qal_load(const char *path, char *err, size_t errlen)
{
    WCHAR w[MAX_PATH * 2];
    if (!qal_wide(path, w, q_countof(w))) {
        Q_snprintf(err, errlen, "bad path");
        return NULL;
    }
    /* Full path only; the DLL's own dependencies resolve from its folder. */
    HMODULE mod = LoadLibraryExW(w, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) {
        DWORD code = GetLastError();
        if (code == ERROR_BAD_EXE_FORMAT)
            Q_snprintf(err, errlen, "wrong bitness (not a 64-bit DLL)");
        else
            Q_snprintf(err, errlen, "LoadLibrary failed (error %lu)", (unsigned long)code);
        return NULL;
    }
    return mod;
}

static void *qal_sym(void *mod, const char *name)
{
    return (void *)GetProcAddress((HMODULE)mod, name);
}

static void qal_unload(void *mod)
{
    if (mod)
        FreeLibrary((HMODULE)mod);
}

static bool qal_file_exists(const char *path)
{
    WCHAR w[MAX_PATH * 2];
    if (!qal_wide(path, w, q_countof(w)))
        return false;
    DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void qal_describe_module(void *mod)
{
    WCHAR w[MAX_PATH * 2];
    if (GetModuleFileNameW((HMODULE)mod, w, q_countof(w)))
        qal_utf8(w, qal_active.module_path, sizeof(qal_active.module_path));
    qal_active.pe_machine = qal_module_machine((HMODULE)mod);
    qal_module_version((HMODULE)mod, qal_active.file_version, sizeof(qal_active.file_version));

    /* The Windows router loads the real implementation as a second DLL.  Name
     * the ones a player is likely to have; a vendor DLL name is reported as a
     * file, never as proof of hardware processing. */
    static const WCHAR *const drivers[] = {
        L"ct_oal.dll", L"wrap_oal.dll", L"sens_oal.dll", L"nvopenal.dll", L"soft_oal.dll"
    };
    qal_active.drivers[0] = 0;
    for (int i = 0; i < (int)q_countof(drivers); i++) {
        HMODULE d = GetModuleHandleW(drivers[i]);
        if (!d || d == (HMODULE)mod)
            continue;
        char path[MAX_OSPATH], ver[32], line[MAX_OSPATH + 64];
        if (!GetModuleFileNameW(d, w, q_countof(w)))
            continue;
        qal_utf8(w, path, sizeof(path));
        qal_module_version(d, ver, sizeof(ver));
        Q_snprintf(line, sizeof(line), "%s%s [%s%s%s]", qal_active.drivers[0] ? "; " : "",
                   path, qal_machine_name(qal_module_machine(d)), ver[0] ? ", " : "", ver);
        Q_strlcat(qal_active.drivers, line, sizeof(qal_active.drivers));
    }
}
#else
static void *qal_load(const char *path, char *err, size_t errlen)
{
    void *mod = NULL;
    Sys_LoadLibrary(path, NULL, &mod);
    if (!mod)
        Q_strlcpy(err, Com_GetLastError(), errlen);
    return mod;
}

static void *qal_sym(void *mod, const char *name)
{
    return Sys_GetProcAddress(mod, name);
}

static void qal_unload(void *mod)
{
    if (mod)
        Sys_FreeLibrary(mod);
}

static bool qal_file_exists(const char *path)
{
    (void)path;
    return true;
}

static void qal_describe_module(void *mod)
{
    (void)mod;
    qal_active.drivers[0] = 0;
}
#endif

#ifdef _WIN32
static bool qal_config_file_info(const char *path, BY_HANDLE_FILE_INFORMATION *info)
{
    HANDLE file = CreateFileA(path, FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        Com_WPrintf("al_binaural: cannot verify %s: CreateFileA error %u; config kept\n",
                    path, (unsigned)GetLastError());
        return false;
    }
    bool ok = GetFileInformationByHandle(file, info);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (!ok)
        Com_WPrintf("al_binaural: cannot verify %s: GetFileInformationByHandle error %u; config kept\n",
                    path, (unsigned)error);
    return ok;
}

// A managed override is process-local. Leave an operator's explicit value
// alone, including one that happens to refer to the profile file.
static WCHAR qal_owned_config[MAX_OSPATH];

static void qal_select_profile_config(void)
{
    WCHAR current[MAX_OSPATH];
    DWORD n = GetEnvironmentVariableW(L"ALSOFT_CONF", current, q_countof(current));
    if (n && (n >= q_countof(current) || !*qal_owned_config || wcscmp(current, qal_owned_config)))
        return;
    if (!sys_homedir || !*sys_homedir->string)
        return;
    char path[MAX_OSPATH];
    WCHAR wide[MAX_OSPATH], full[MAX_OSPATH];
    if (Q_concat(path, sizeof(path), sys_homedir->string, "/alsoft.ini") >= sizeof(path) ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, q_countof(wide)))
        return;
    DWORD len = GetFullPathNameW(wide, q_countof(full), full, NULL);
    if (len && len < q_countof(full) && SetEnvironmentVariableW(L"ALSOFT_CONF", full))
        wcscpy(qal_owned_config, full);
}

qal_config_match_t QAL_CompareUserConfig(const char *path)
{
    char config[MAX_OSPATH];
    SetLastError(ERROR_SUCCESS);
    WCHAR current[MAX_OSPATH];
    DWORD wc = GetEnvironmentVariableW(L"ALSOFT_CONF", current, q_countof(current));
    if (*qal_owned_config && wc && wc < q_countof(current) && !wcscmp(current, qal_owned_config))
        return QAL_CONFIG_DISTINCT;
    DWORD len = GetEnvironmentVariableA("ALSOFT_CONF", config, sizeof(config));
    if (!len) {
        DWORD error = GetLastError();
        if (error == ERROR_SUCCESS || error == ERROR_ENVVAR_NOT_FOUND)
            return QAL_CONFIG_DISTINCT;
        Com_WPrintf("al_binaural: cannot read ALSOFT_CONF: error %u; config kept\n",
                    (unsigned)error);
        return QAL_CONFIG_UNKNOWN;
    }
    if (len >= sizeof(config)) {
        Com_WPrintf("al_binaural: ALSOFT_CONF path is too long; config kept\n");
        return QAL_CONFIG_UNKNOWN;
    }
    const char *name = !strncmp(config, "\\\\?\\", 4) ? config + 4 : config;
    for (; *name; name++) {
        // The ANSI environment may substitute '?' for an unrepresentable character.
        if ((unsigned char)*name >= 0x80 || *name == '?') {
            Com_WPrintf("al_binaural: cannot verify a non-ASCII ALSOFT_CONF path; config kept\n");
            return QAL_CONFIG_UNKNOWN;
        }
    }
    if (!strcmp(path, config))
        return QAL_CONFIG_SAME;

    BY_HANDLE_FILE_INFORMATION target, user;
    if (!qal_config_file_info(path, &target) || !qal_config_file_info(config, &user))
        return QAL_CONFIG_UNKNOWN;

    if (target.dwVolumeSerialNumber == user.dwVolumeSerialNumber
        && target.nFileIndexHigh == user.nFileIndexHigh
        && target.nFileIndexLow == user.nFileIndexLow)
        return QAL_CONFIG_SAME;
    return QAL_CONFIG_DISTINCT;
}
#endif

/* ---------------------------------------------------------------------
   Cvars
   --------------------------------------------------------------------- */

static void al_provider_changed(cvar_t *self)
{
    /* A new selection is the user's retry of the 32-bit helper. */
    qal_bridge_latched = false;
    qal_bridge_latch_reason[0] = 0;

    int v = Cvar_ClampInteger(self, 0, 3);
    if (v != 3)
        qal_last_64bit_provider = v;
    /* The switch on the 32-bit page follows the choice (FROM_CODE: no callback). */
    if (al_bridge_on)
        Cvar_SetByVar(al_bridge_on, v == 3 ? "1" : "0", FROM_CODE);
    /* HF1 round 7 (PO): the choice applies by itself, with one restart. */
    S_DriverChoiceChanged();
}

/* HF1 round 7 (PO 11.11): the 32-bit page offers one switch instead of the
 * list of drivers.  On selects the 32-bit driver; Off returns to the 64-bit
 * choice selected before 32-bit sound was switched on in this session, or to
 * Automatic when the session started with it.  The switch is session-only and
 * derived: what is saved is al_provider, set here as a menu change so it is
 * saved and applied like the driver rows. */
static void al_bridge_on_changed(cvar_t *self)
{
    int v = Cvar_ClampInteger(al_provider, 0, 3);
    if (self->integer && v != 3)
        Cvar_SetByVar(al_provider, "3", FROM_MENU);
    else if (!self->integer && v == 3)
        Cvar_SetByVar(al_provider, va("%d", qal_last_64bit_provider >= 0 ? qal_last_64bit_provider : 0), FROM_MENU);
    /* What the switch shows is what was accepted (another value, or a refused
     * change, puts it back). */
    Cvar_SetByVar(self, Cvar_ClampInteger(al_provider, 0, 3) == 3 ? "1" : "0", FROM_CODE);
}

void QAL_RegisterCvars(void)
{
    /* Registered from S_Init before any early return, so the menu and the
     * global config see the final flags even while sound is off. */
    al_provider = Cvar_Get("al_provider", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_provider->changed = al_provider_changed;
    {
        int v = Cvar_ClampInteger(al_provider, 0, 3);
        if (qal_last_64bit_provider < 0)
            qal_last_64bit_provider = v != 3 ? v : 0;
        al_bridge_on = Cvar_Get("al_bridge_on", "0", CVAR_SESSION_ONLY);
        al_bridge_on->changed = al_bridge_on_changed;
        Cvar_SetByVar(al_bridge_on, v == 3 ? "1" : "0", FROM_CODE);
    }
    /* 1.6 Final kept al_device in no config at all; an empty value (the
     * default every existing player has) still means the provider's default. */
    al_device = Cvar_Get("al_device", "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Fable review round 2 (B1R): a DLL loaded into the game - only from the
     * process command line, read-only afterwards. */
    al_test_library = Cvar_GetCommandLineOnly("al_test_library", "", CVAR_SESSION_ONLY);
    QALB_RegisterCvars();
}

/* ---------------------------------------------------------------------
   Release / shutdown
   --------------------------------------------------------------------- */

static void qal_reset_exported(void)
{
    qal_efx_reverb = false;
    qal_max_sends = 0;
    qal_source_resampler = false;
    qal_num_resamplers = 0;
    qal_default_resampler = 0;
    qalGetStringiSOFT = NULL;
    qal_hrtf_ext = false;
    qal_soft_config = false;
    qal_output_mode_ext = false;
    qal_hrtf_status = -1;
    qal_output_mode = 0;
}

static void qal_capture_release(void)
{
    qalcCaptureOpenDevice = NULL;
    qalcCaptureCloseDevice = NULL;
    qalcCaptureStart = NULL;
    qalcCaptureStop = NULL;
    qalcCaptureSamples = NULL;
    qal_capture_available = false;
    qal_cap.getString = NULL;
    qal_cap.getIntegerv = NULL;
    qal_unload(qal_cap.handle);
    qal_cap.handle = NULL;
    qal_cap.origin[0] = 0;
}

/* Releases everything a native candidate created, in reverse order. */
static void qal_release_native(void)
{
    if (context) {
        qalcMakeContextCurrent(NULL);
        qalcDestroyContext(context);
        context = NULL;
    }
    if (device) {
        qalcCloseDevice(device);
        device = NULL;
    }

    for (int i = 0; i < q_countof(sections); i++) {
        const alsection_t *sec = &sections[i];
        const alfunction_t *func;

        for (func = sec->functions; func->name; func++)
            *(void **)func->dest = NULL;
    }
    qalcGetError = NULL;

    qal_unload(handle);
    handle = NULL;
}

void QAL_Shutdown(void)
{
    qal_capture_release();
    if (qal_active.kind == QAL_KIND_BRIDGE)
        QALB_Unbind();
    else
        qal_release_native();
    qal_reset_exported();
    memset(&qal_active, 0, sizeof(qal_active));
    qal_applied_provider = -1;
    qal_applied_device[0] = 0;

    if (al_hrtf)
        al_hrtf->flags &= ~CVAR_SOUND;
}

/* ---------------------------------------------------------------------
   Devices
   --------------------------------------------------------------------- */

static const char *raw_device_list(void)
{
    if (!qalcIsExtensionPresent || !qalcGetString)
        return NULL;
    if (qalcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT"))
        return qalcGetString(NULL, ALC_ALL_DEVICES_SPECIFIER);

    return qalcGetString(NULL, ALC_DEVICE_SPECIFIER);
}

static const char *get_device_list(void)
{
    if (qal_active.kind == QAL_KIND_BRIDGE)
        return QALB_DeviceList();
    const char *raw = raw_device_list();
#ifdef _WIN32
    /* the same entries as UTF-8 (double-NUL list) */
    static char list[8192];
    size_t off = 0;
    if (!raw)
        return NULL;
    memset(list, 0, sizeof(list));
    for (const char *d = raw; *d; d += strlen(d) + 1) {
        char conv[512];
        qal_name_utf8(d, conv, sizeof(conv));
        size_t n = strlen(conv);
        if (off + n + 2 >= sizeof(list))
            break;
        memcpy(list + off, conv, n);
        off += n + 1;
    }
    return list;
#else
    return raw;
#endif
}

/* The driver's own spelling of a UTF-8 device choice (native providers). */
static const char *raw_device_name(const char *utf8)
{
#ifdef _WIN32
    const char *raw = raw_device_list();
    for (const char *d = raw; d && *d; d += strlen(d) + 1) {
        char conv[512];
        qal_name_utf8(d, conv, sizeof(conv));
        if (!strcmp(conv, utf8))
            return d;
    }
#endif
    return utf8;
}

const char *QAL_GetDeviceList(void)
{
    return get_device_list();
}

const ALCchar *QAL_EnumerateCaptureDevices(void)
{
    if (!qal_capture_available || !qal_cap.getString)
        return NULL;
    return qal_cap.getString(NULL, ALC_CAPTURE_DEVICE_SPECIFIER);
}

const ALCchar *QAL_GetDefaultCaptureDevice(void)
{
    if (!qal_capture_available || !qal_cap.getString)
        return NULL;
    return qal_cap.getString(NULL, ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER);
}

bool QAL_UsingDefaultDevice(void)
{
    /* The device the running backend asked for: empty = the OS default. */
    if (qal_active.kind == QAL_KIND_NONE)
        return al_device && al_device->string[0] == 0;
    return qal_applied_device[0] == 0;
}

static void print_device_list(void)
{
    const char *list = get_device_list();
    if (!list || !*list) {
        Com_Printf("No devices available\n");
        return;
    }

    Com_Printf("Available devices:\n");
    do {
        Com_Printf("%s\n", list);
        list += strlen(list) + 1;
    } while (*list);
}

static void qal_clear_alc_error(ALCdevice *dev)
{
    if (qalcGetError)
        qalcGetError(dev);
}

/* ---------------------------------------------------------------------
   Capture binding (D4)
   --------------------------------------------------------------------- */

static bool qal_capture_bind_from(void *mod, bool own, const char *origin)
{
    void *fn[7] = {
        qal_sym(mod, "alcCaptureOpenDevice"), qal_sym(mod, "alcCaptureCloseDevice"),
        qal_sym(mod, "alcCaptureStart"), qal_sym(mod, "alcCaptureStop"),
        qal_sym(mod, "alcCaptureSamples"), qal_sym(mod, "alcGetString"),
        qal_sym(mod, "alcGetIntegerv"),
    };
    for (int i = 0; i < 7; i++) {
        if (!fn[i]) {
            if (own)
                qal_unload(mod);
            return false;
        }
    }
    qalcCaptureOpenDevice  = (LPALCCAPTUREOPENDEVICE)fn[0];
    qalcCaptureCloseDevice = (LPALCCAPTURECLOSEDEVICE)fn[1];
    qalcCaptureStart       = (LPALCCAPTURESTART)fn[2];
    qalcCaptureStop        = (LPALCCAPTURESTOP)fn[3];
    qalcCaptureSamples     = (LPALCCAPTURESAMPLES)fn[4];
    qal_cap.getString      = (LPALCGETSTRING)fn[5];
    qal_cap.getIntegerv    = (LPALCGETINTEGERV)fn[6];
    qal_cap.handle = own ? mod : NULL;
    Q_strlcpy(qal_cap.origin, origin, sizeof(qal_cap.origin));
    qal_capture_available = true;
    return true;
}

static void qal_capture_bind(void)
{
    qal_capture_release();
#ifdef _WIN32
    char dir[MAX_OSPATH], path[MAX_OSPATH], err[128];
    if (qal_exe_dir(dir, sizeof(dir))) {
        Q_concat(path, sizeof(path), dir, "soft_oal.dll");
        void *mod = qal_file_exists(path) ? qal_load(path, err, sizeof(err)) : NULL;
        if (mod && qal_capture_bind_from(mod, true, "bundled OpenAL Soft"))
            return;
    }
#endif
    if (qal_active.kind != QAL_KIND_BRIDGE && handle &&
        qal_capture_bind_from(handle, false, "playback provider"))
        return;
    Com_DPrintf("ALC capture: unavailable\n");
}

/* ---------------------------------------------------------------------
   Native candidates
   --------------------------------------------------------------------- */

static int qal_build_plan(int provider, qal_candidate_t *out)
{
    int n = 0;

    if (al_test_library && al_test_library->string[0]) {
        /* Session-only developer override (local qualification): replaces the
         * native candidate paths; ';' separates several in order. */
        char buf[MAX_STRING_CHARS];
        Q_strlcpy(buf, al_test_library->string, sizeof(buf));
        for (char *s = buf, *e; s && *s && n < QAL_MAX_CANDIDATES; s = e) {
            e = strchr(s, ';');
            if (e)
                *e++ = 0;
            out[n].kind = QAL_KIND_TEST;
            out[n].optional = false;
            Q_strlcpy(out[n].path, s, sizeof(out[n].path));
            n++;
        }
        return n;
    }

#ifdef _WIN32
    char exe[MAX_OSPATH], sys[MAX_OSPATH];
    bool have_exe = qal_exe_dir(exe, sizeof(exe));
    bool have_sys = qal_system_dir(sys, sizeof(sys));

    if ((provider == 0 || provider == 1) && have_exe) {
        out[n].kind = QAL_KIND_SOFT;
        out[n].optional = false;
        Q_concat(out[n].path, sizeof(out[n].path), exe, "soft_oal.dll");
        n++;
    }
    if (provider == 0 && have_exe) {
        out[n].kind = QAL_KIND_LOCAL;
        out[n].optional = true;
        Q_concat(out[n].path, sizeof(out[n].path), exe, "OpenAL32.dll");
        n++;
    }
    if ((provider == 0 || provider == 2) && have_sys) {
        out[n].kind = QAL_KIND_SYSTEM;
        out[n].optional = false;
        Q_concat(out[n].path, sizeof(out[n].path), sys, "OpenAL32.dll");
        n++;
    }
#else
    static const char *const names[] = {
#ifdef __APPLE__
        "libopenal.1.dylib", "libopenal.dylib"
#else
        "libopenal.so.1", "libopenal.so"
#endif
    };
    if (provider != 3) {
        for (int i = 0; i < (int)q_countof(names) && n < QAL_MAX_CANDIDATES; i++) {
            out[n].kind = QAL_KIND_SYSTEM;
            out[n].optional = false;
            Q_strlcpy(out[n].path, names[i], sizeof(out[n].path));
            n++;
        }
    }
#endif
    return n;
}

static void qal_build_attrs(ALCint *attrs, int max, bool hrtf_ext, bool output_ext)
{
    int n = 0;

    // HRTF control: al_binaural is canonical, al_hrtf is backward compat.
    // Use al_binaural if set (>0), otherwise fall back to al_hrtf.
    int binaural = al_binaural->integer;
    int hrtf_val = al_hrtf->integer;
    int hrtf_request = binaural ? binaural : hrtf_val;

    if (hrtf_ext && hrtf_request != 1) {
        attrs[n++] = ALC_HRTF_SOFT;
        attrs[n++] = hrtf_request > 1;  // 0→false (disable), 2→true (enable)
    }

    // Output mode (binaural encoding).
    if (output_ext) {
        int enc = al_binaural_encoding->integer;
        ALCint mode = 0;
        switch (enc) {
        case 1: mode = ALC_STEREO_BASIC_SOFT; break;
        case 2: mode = ALC_STEREO_HRTF_SOFT;  break;
        case 3: mode = ALC_STEREO_UHJ_SOFT;   break;
        }
        if (mode) {
            attrs[n++] = ALC_OUTPUT_MODE_SOFT;
            attrs[n++] = mode;
        }
    }

    // Request higher output rate via s_khz if available.
    int req_freq = QAL_RequestedFrequency();
    if (req_freq > 0) {
        attrs[n++] = ALC_FREQUENCY;
        attrs[n++] = req_freq;
    }

    Q_assert(n < max);
    attrs[n] = 0; // terminator
}

/* For the 32-bit helper: the same attributes, filtered by the helper against
 * what its device supports. */
void QAL_BuildAttrs(int *attrs, int max)
{
    if (!al_hrtf)
        al_hrtf = Cvar_Get("al_hrtf", "0", CVAR_Q2PROXCFG_GLOBAL);
    if (!al_binaural)
        al_binaural = Cvar_Get("al_binaural", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    if (!al_binaural_encoding)
        al_binaural_encoding = Cvar_Get("al_binaural_encoding", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    qal_build_attrs(attrs, max, true, true);
}

int QAL_RequestedFrequency(void)
{
    cvar_t *khz = Cvar_Get("s_khz", "44", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    switch (khz->integer) {
    case 96:  return 96000;
    case 48:  return 48000;
    case 44:  return 44100;
    }
    return 0;
}

static void qal_bind_extensions(void)
{
    const alsection_t *sec;
    const alfunction_t *func;
    int i;

    for (i = 0, sec = sections; i < q_countof(sections); i++, sec++) {
        if (!sec->extension)
            continue;
        if (!qalcIsExtensionPresent(device, sec->extension))
            continue;

        /* EFX functions come only from alGetProcAddress, the provider's
         * authority for its extensions; exported symbols are not proof that
         * the opened device supports them.  (Capture, an ALC extension, is
         * bound separately from exports, see qal_capture_bind.) */
        for (func = sec->functions; func->name; func++) {
            void *addr = qalGetProcAddress(func->name);
            if (!addr)
                break;
            *(void **)func->dest = addr;
        }

        if (func->name) {
            for (func = sec->functions; func->name; func++)
                *(void **)func->dest = NULL;

            Com_EPrintf("Couldn't load extension %s\n", sec->extension);
            continue;
        }

        Com_DPrintf("Loaded extension %s\n", sec->extension);
    }
}

static void qal_probe_capabilities(void)
{
    const char *renderer = qalGetString(AL_RENDERER);
    qal_soft_config = renderer && strstr(renderer, "OpenAL Soft") != NULL;
    // Capture actual HRTF status after context creation.
    if (qal_hrtf_ext) {
        ALCint status = -1;
        qalcGetIntegerv(device, ALC_HRTF_STATUS_SOFT, 1, &status);
        qal_hrtf_status = status;
    }

    // probe EFX reverb capability: EFX present + at least one aux send slot
    if (qalGenEffects && qalGenAuxiliaryEffectSlots) {
        ALCint max_sends = 0;
        qalcGetIntegerv(device, ALC_MAX_AUXILIARY_SENDS, 1, &max_sends);
        qal_efx_reverb = (max_sends >= 1);
        qal_max_sends = max_sends;
        Com_DPrintf("ALC_MAX_AUXILIARY_SENDS: %d\n", max_sends);
    }

    // probe AL_SOFT_source_resampler — require both query functions
    if (qalIsExtensionPresent("AL_SOFT_source_resampler")) {
        LPALGETSTRINGISOFT getStringi = (LPALGETSTRINGISOFT)qalGetProcAddress("alGetStringiSOFT");
        LPALGETINTEGER getInteger = (LPALGETINTEGER)qalGetProcAddress("alGetInteger");
        if (getStringi && getInteger) {
            ALint n = getInteger(AL_NUM_RESAMPLERS_SOFT);
            ALint d = getInteger(AL_DEFAULT_RESAMPLER_SOFT);
            if (n > 0 && d >= 0 && d < n) {
                qalGetStringiSOFT = getStringi;
                qal_source_resampler = true;
                qal_num_resamplers = n;
                qal_default_resampler = d;
                Com_DPrintf("AL_SOFT_source_resampler: %d resamplers, default=%d (%s)\n",
                            n, d, getStringi(AL_RESAMPLER_NAME_SOFT, d));
            }
        }
    }

    if (qal_output_mode_ext) {
        ALCint mode = 0;
        qalcGetIntegerv(device, ALC_OUTPUT_MODE_SOFT, 1, &mode);
        qal_output_mode = mode;
        Com_DDPrintf("ALC_OUTPUT_MODE_SOFT: %#x\n", mode);
    }
}

static void qal_effective_device_name(void)
{
    const char *name = NULL;
    if (qalcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT"))
        name = qalcGetString(device, ALC_ALL_DEVICES_SPECIFIER);
    if (!name || !*name)
        name = qalcGetString(device, ALC_DEVICE_SPECIFIER);
#ifdef _WIN32
    qal_name_utf8(name ? name : "", qal_active.device, sizeof(qal_active.device));
#else
    Q_strlcpy(qal_active.device, name ? name : "", sizeof(qal_active.device));
#endif
}

/* Opens one native candidate up to a current context.  On failure everything
 * created is released and `err` names the step. */
static bool qal_open_native(const qal_candidate_t *c, char *err, size_t errlen)
{
    const alsection_t *sec = &sections[0];
    const alfunction_t *func;
    ALCint major = 0, minor = 0;

    if (c->optional && !qal_file_exists(c->path)) {
        Q_strlcpy(err, "not present", errlen);
        return false;
    }

    handle = qal_load(c->path, err, errlen);
    if (!handle)
        return false;

    for (func = sec->functions; func->name; func++) {
        void *addr = qal_sym(handle, func->name);
        if (!addr) {
            Q_snprintf(err, errlen, "missing export %s", func->name);
            goto fail;
        }
        *(void **)func->dest = addr;
    }
    qalcGetError = (LPALCGETERROR_)qal_sym(handle, "alcGetError");

    if (!strcmp(al_device->string, "?")) {
        print_device_list();
        Cvar_Reset(al_device);
    }

    const char *want = al_device->string[0] ? al_device->string : NULL;
    qal_clear_alc_error(NULL);
    device = qalcOpenDevice(want ? raw_device_name(want) : NULL);
    if (!device && want) {
        /* Keep the saved name for a later retry; report the fallback once. */
        qal_clear_alc_error(NULL);
        device = qalcOpenDevice(NULL);
        if (device) {
            qal_active.device_fallback = true;
            Q_strlcpy(qal_active.requested_device, want, sizeof(qal_active.requested_device));
        }
    }
    if (!device) {
        Q_snprintf(err, errlen, "alcOpenDevice(%s) failed", want ? want : "default");
        goto fail;
    }

    /* Version from the OPENED device.  OpenAL 1.1 permits a NULL query, but
     * the Creative/NVIDIA router answers 0.0 there and 1.1 here. */
    qal_clear_alc_error(device);
    qalcGetIntegerv(device, ALC_MAJOR_VERSION, 1, &major);
    qalcGetIntegerv(device, ALC_MINOR_VERSION, 1, &minor);
    if (major < 1 || minor < 0 || (major == 1 && minor == 0)) {
        Q_snprintf(err, errlen, "device reports OpenAL %d.%d, 1.1 required", (int)major, (int)minor);
        goto fail;
    }

    Com_DDPrintf("ALC_EXTENSIONS: %s\n", qalcGetString(device, ALC_EXTENSIONS));

    {
        ALCint attrs[12];
        qal_hrtf_ext = qalcIsExtensionPresent(device, "ALC_SOFT_HRTF");
        qal_output_mode_ext = qalcIsExtensionPresent(device, "ALC_SOFT_output_mode");
        qal_build_attrs(attrs, q_countof(attrs), qal_hrtf_ext, qal_output_mode_ext);
        qal_clear_alc_error(device);
        context = qalcCreateContext(device, attrs[0] ? attrs : NULL);
        if (!context && attrs[0]) {
            /* A provider that rejects the requested attributes still gets its
             * own defaults rather than being skipped. */
            qal_clear_alc_error(device);
            context = qalcCreateContext(device, NULL);
            if (context)
                qal_active.attrs_rejected = true;
        }
    }
    if (!context) {
        Q_strlcpy(err, "alcCreateContext failed", errlen);
        goto fail;
    }

    if (!qalcMakeContextCurrent(context)) {
        Q_strlcpy(err, "alcMakeContextCurrent failed", errlen);
        goto fail;
    }

    qalGetError();
    qal_bind_extensions();
    qal_probe_capabilities();
    qal_effective_device_name();
    return true;

fail:
    qal_release_native();
    qal_reset_exported();
    return false;
}

static void qal_record_failure(qal_kind_t kind, const char *path, const char *why)
{
    if (qal_sel.count >= QAL_MAX_CANDIDATES)
        return;
    qal_candidate_result_t *r = &qal_sel.results[qal_sel.count++];
    r->kind = kind;
    Q_strlcpy(r->path, path, sizeof(r->path));
    Q_strlcpy(r->reason, why, sizeof(r->reason));
}

static void qal_print_summary(void)
{
    const qal_active_t *a = &qal_active;
    Com_Printf("OpenAL: %s - device \"%s\", %d Hz, %s\n",
               QAL_KindName(a->kind), a->device, QAL_GetSampleRate(),
               qal_sel.provider == 0 ? "selected automatically" : "selected in settings");
    if (a->module_path[0])
        Com_Printf("OpenAL module: %s [%s%s%s]\n", a->module_path,
                   QAL_MachineName(a->pe_machine), a->file_version[0] ? ", " : "", a->file_version);
    if (a->drivers[0])
        Com_Printf("OpenAL driver: %s\n", a->drivers);
    if (a->device_fallback)
        Com_WPrintf("OpenAL: device \"%s\" is not available; using the default device. "
                    "The saved choice is kept.\n", a->requested_device);
    if (qal_sel.note[0])
        Com_WPrintf("%s\n", qal_sel.note);
}

const char *QAL_MachineName(unsigned machine)
{
#ifdef _WIN32
    return qal_machine_name(machine);
#else
    (void)machine;
    return "native";
#endif
}

/* ---------------------------------------------------------------------
   QAL_Init
   --------------------------------------------------------------------- */

int QAL_Init(qal_accept_t accept)
{
    qal_candidate_t plan[QAL_MAX_CANDIDATES];
    char err[256];
    int provider, n;

#ifdef _WIN32
    qal_select_profile_config();
#endif
    QAL_RegisterCvars();
    al_hrtf = Cvar_Get("al_hrtf", "0", CVAR_Q2PROXCFG_GLOBAL);
    al_binaural = Cvar_Get("al_binaural", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_encoding = Cvar_Get("al_binaural_encoding", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    qal_reset_exported();
    memset(&qal_active, 0, sizeof(qal_active));
    memset(&qal_sel, 0, sizeof(qal_sel));

    provider = Cvar_ClampInteger(al_provider, 0, 3);
    qal_sel.provider = provider;
    qal_last_result = QAL_RESULT_FAIL;

    if (provider == 3) {
        if (qal_bridge_latched) {
            if (!QALB_FallbackEnabled()) {
                Q_snprintf(qal_sel.note, sizeof(qal_sel.note),
                           "32-bit sound is not available: %s. Native fallback is off; sound is stopped.",
                           qal_bridge_latch_reason);
                Com_SetLastError(qal_sel.note);
                qal_last_result = QAL_RESULT_STOPPED;
                return QAL_RESULT_STOPPED;
            }
            Q_snprintf(qal_sel.note, sizeof(qal_sel.note),
                       "32-bit sound is not available: %s. Using 64-bit sound for this session "
                       "(%u ms after the failure).", qal_bridge_latch_reason,
                       QALB_FailedAtMs() ? Sys_Milliseconds() - QALB_FailedAtMs() : 0u);
            qal_sel.fallback_from_bridge = true;
            provider = 0;
        } else {
            int r = QALB_Init(accept, &qal_active, err, sizeof(err));
            if (r == QAL_RESULT_PENDING) {
                qal_last_result = r;
                Com_SetLastError("waiting for the 32-bit audio helper");
                return r;
            }
            if (r >= 0) {
                qal_active.kind = QAL_KIND_BRIDGE;
                qal_applied_provider = 3;
                Q_strlcpy(qal_applied_device, QALB_RequestedDevice(), sizeof(qal_applied_device));
                qal_capture_bind();
                qal_print_summary();
                qal_last_result = r;
                return r;
            }
            /* Failed while binding the ready helper (e.g. too few sources). */
            QAL_LatchBridgeFailure(err);
            return QAL_Init(accept);
        }
    }

    /* Leaving value 3, or falling back from it, removes the helper. */
    QALB_Stop();

    n = qal_build_plan(provider, plan);
    if (al_test_library->string[0])
        Com_WPrintf("OpenAL: developer override al_test_library is active: %s\n", al_test_library->string);

    for (int i = 0; i < n; i++) {
        qal_candidate_t *c = &plan[i];
        memset(&qal_active, 0, sizeof(qal_active));
        err[0] = 0;
        Com_DPrintf("OpenAL: trying %s (%s)\n", QAL_KindName(c->kind), c->path);
        if (!qal_open_native(c, err, sizeof(err))) {
            if (!(c->optional && !strcmp(err, "not present")))
                Com_Printf("OpenAL: %s unavailable: %s\n", QAL_KindName(c->kind), err);
            qal_record_failure(c->kind, c->path, err);
            continue;
        }
        if (accept && !accept(err, sizeof(err))) {
            Com_Printf("OpenAL: %s unavailable: %s\n", QAL_KindName(c->kind), err);
            qal_record_failure(c->kind, c->path, err);
            qal_release_native();
            qal_reset_exported();
            continue;
        }

        qal_active.kind = c->kind;
        qal_sel.effective = c->kind;
        qal_describe_module(handle);
        if (!qal_active.module_path[0])
            Q_strlcpy(qal_active.module_path, c->path, sizeof(qal_active.module_path));
        qal_applied_provider = Cvar_ClampInteger(al_provider, 0, 3);
        Q_strlcpy(qal_applied_device, al_device->string, sizeof(qal_applied_device));

        al_hrtf->flags |= qal_hrtf_ext ? CVAR_SOUND : 0;
        al_binaural->flags |= CVAR_SOUND;
        al_binaural_encoding->flags |= CVAR_SOUND;

        qal_capture_bind();
        qal_print_summary();

        qal_last_result = (qal_output_mode_ext && qal_output_mode != ALC_STEREO_BASIC_SOFT) ? 1 : 0;
        return qal_last_result;
    }

    if (!n)
        Q_strlcpy(err, "no OpenAL library for this selection", sizeof(err));
    Com_SetLastError(qal_sel.count ? qal_sel.results[qal_sel.count - 1].reason : err);
    qal_last_result = QAL_RESULT_FAIL;
    return QAL_RESULT_FAIL;
}

int QAL_LastResult(void)
{
    return qal_last_result;
}

bool QAL_RequestIsExplicit(void)
{
    /* Values 1..3 are an explicit request; a failed start must not rewrite the
     * saved engine choice (HF1 D2).  Auto keeps the 1.6 Final behaviour. */
    return al_provider && Cvar_ClampInteger(al_provider, 0, 3) != 0;
}

void QAL_LatchBridgeFailure(const char *reason)
{
    qal_bridge_latched = true;
    Q_strlcpy(qal_bridge_latch_reason, reason && *reason ? reason : "unknown error",
              sizeof(qal_bridge_latch_reason));
}

void QAL_ClearBridgeFailure(void)
{
    qal_bridge_latched = false;
    qal_bridge_latch_reason[0] = 0;
}

const char *QAL_BridgeFailure(void)
{
    return qal_bridge_latched ? qal_bridge_latch_reason : NULL;
}

const qal_active_t *QAL_Active(void)
{
    return &qal_active;
}

const qal_selection_t *QAL_Selection(void)
{
    return &qal_sel;
}

/* HF1 round 8 (Codex r10 review P1): replaces QAL_RestartPending, which
 * answered "nothing pending" whenever nothing ran - QAL_Shutdown clears the
 * applied choice before every start, so after ANY failed start the driver page
 * said "Selection applied".  True only while an OpenAL backend runs AND it was
 * started for the current driver and device.  A status for the page only: it
 * never asks for a restart (a failed helper must not loop). */
bool QAL_RunningMatchesChoice(void)
{
    if (!al_provider || !al_device || qal_active.kind == QAL_KIND_NONE || qal_applied_provider < 0)
        return false;
    int want = Cvar_ClampInteger(al_provider, 0, 3);
    if (want != qal_applied_provider)
        return false;
    if (want == 3)
        return !strcmp(QALB_WantedDevice(), qal_applied_device);
    return !strcmp(al_device->string, qal_applied_device);
}

int QAL_GetSampleRate(void)
{
    ALCint freq = 0;
    if (qal_active.kind == QAL_KIND_BRIDGE)
        freq = QALB_SampleRate();
    else if (device && qalcGetIntegerv)
        qalcGetIntegerv(device, ALC_FREQUENCY, 1, &freq);

    // sanity check (allow up to 192 kHz for high-precision output)
    if (freq < 11025 || freq > 192000)
        return 0;

    return freq;
}

ALCint QAL_GetCaptureSamples(ALCdevice *cap_device)
{
    ALCint count = 0;
    if (cap_device && qal_cap.getIntegerv)
        qal_cap.getIntegerv(cap_device, ALC_CAPTURE_SAMPLES, 1, &count);
    return count;
}

const char *QAL_CaptureOrigin(void)
{
    return qal_capture_available ? qal_cap.origin : "unavailable";
}
