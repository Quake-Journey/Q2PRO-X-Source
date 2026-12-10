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

#pragma once

#define AL_NO_PROTOTYPES

#include <AL/al.h>
#include <AL/alext.h>
#include <AL/efx.h>
#include <AL/efx-presets.h>

#ifndef QALAPI
#define QALAPI extern
#endif

#ifndef AL_SOFT_direct_channels_remix
#define AL_REMIX_UNMATCHED_SOFT     0x0002
#endif

// AL 1.1
QALAPI LPALBUFFERDATA qalBufferData;
QALAPI LPALSOURCE3I qalSource3i;
QALAPI LPALBUFFERIV qalBufferiv;
QALAPI LPALDELETEBUFFERS qalDeleteBuffers;
QALAPI LPALDELETESOURCES qalDeleteSources;
QALAPI LPALDISABLE qalDisable;
QALAPI LPALDISTANCEMODEL qalDistanceModel;
QALAPI LPALENABLE qalEnable;
QALAPI LPALGENBUFFERS qalGenBuffers;
QALAPI LPALGENSOURCES qalGenSources;
QALAPI LPALGETENUMVALUE qalGetEnumValue;
QALAPI LPALGETERROR qalGetError;
QALAPI LPALGETPROCADDRESS qalGetProcAddress;
QALAPI LPALGETSOURCEF qalGetSourcef;
QALAPI LPALGETSOURCEI qalGetSourcei;
QALAPI LPALGETSTRING qalGetString;
QALAPI LPALISEXTENSIONPRESENT qalIsExtensionPresent;
QALAPI LPALLISTENER3F qalListener3f;
QALAPI LPALLISTENERF qalListenerf;
QALAPI LPALLISTENERFV qalListenerfv;
QALAPI LPALSOURCE3F qalSource3f;
QALAPI LPALSOURCEPAUSE qalSourcePause;
QALAPI LPALSOURCEPLAY qalSourcePlay;
QALAPI LPALSOURCEQUEUEBUFFERS qalSourceQueueBuffers;
QALAPI LPALSOURCESTOP qalSourceStop;
QALAPI LPALSOURCEUNQUEUEBUFFERS qalSourceUnqueueBuffers;
QALAPI LPALSOURCEF qalSourcef;
QALAPI LPALSOURCEI qalSourcei;

// ALC_EXT_EFX (filters)
QALAPI LPALDELETEFILTERS qalDeleteFilters;
QALAPI LPALFILTERF qalFilterf;
QALAPI LPALFILTERI qalFilteri;
QALAPI LPALGENFILTERS qalGenFilters;

// ALC_EXT_EFX (effects + aux slots)
QALAPI LPALGENEFFECTS qalGenEffects;
QALAPI LPALDELETEEFFECTS qalDeleteEffects;
QALAPI LPALEFFECTI qalEffecti;
QALAPI LPALEFFECTF qalEffectf;
QALAPI LPALEFFECTFV qalEffectfv;
QALAPI LPALGENAUXILIARYEFFECTSLOTS qalGenAuxiliaryEffectSlots;
QALAPI LPALDELETEAUXILIARYEFFECTSLOTS qalDeleteAuxiliaryEffectSlots;
QALAPI LPALAUXILIARYEFFECTSLOTI qalAuxiliaryEffectSloti;
QALAPI LPALAUXILIARYEFFECTSLOTF qalAuxiliaryEffectSlotf;

extern bool qal_efx_reverb;  // ALC_EXT_EFX present + ALC_MAX_AUXILIARY_SENDS >= 1
extern int  qal_max_sends;   // ALC_MAX_AUXILIARY_SENDS value (0 if EFX unavailable)

// Binaural / HRTF runtime state (set during QAL_Init).
extern bool qal_hrtf_ext;          // ALC_SOFT_HRTF supported
extern bool qal_output_mode_ext;   // ALC_SOFT_output_mode supported
extern bool qal_soft_config;       // running native implementation reads alsoft.ini
extern int  qal_hrtf_status;       // ALC_HRTF_STATUS_SOFT (-1 = unavailable)
extern int  qal_output_mode;       // ALC_OUTPUT_MODE_SOFT (0 = unavailable)

// AL_SOFT_source_resampler
typedef const ALchar *(AL_APIENTRY *LPALGETSTRINGISOFT)(ALenum pname, ALsizei index);
QALAPI LPALGETSTRINGISOFT qalGetStringiSOFT;
extern bool qal_source_resampler;  // AL_SOFT_source_resampler available
extern int  qal_num_resamplers;    // AL_NUM_RESAMPLERS_SOFT (0 if unavailable)
extern int  qal_default_resampler; // AL_DEFAULT_RESAMPLER_SOFT

// ALC capture (ALC 1.1) — loaded from the same OpenAL library handle.
// Available only when s_started == SS_OAL.  qal_capture_available is set
// true by QAL_Init() when all five functions loaded successfully.
QALAPI LPALCCAPTUREOPENDEVICE  qalcCaptureOpenDevice;
QALAPI LPALCCAPTURECLOSEDEVICE qalcCaptureCloseDevice;
QALAPI LPALCCAPTURESTART       qalcCaptureStart;
QALAPI LPALCCAPTURESTOP        qalcCaptureStop;
QALAPI LPALCCAPTURESAMPLES     qalcCaptureSamples;
extern bool qal_capture_available;

// Returns the number of captured samples ready to read from `device`.
// Wraps the static qalcGetIntegerv(device, ALC_CAPTURE_SAMPLES, ...).
ALCint QAL_GetCaptureSamples(ALCdevice *device);

// Returns a double-null-terminated list of available capture device names,
// or NULL if ALC_EXT_CAPTURE is not available. Pointer is owned by the
// OpenAL library (do not free). Each name is a simple ASCII/UTF-8 string.
const ALCchar *QAL_EnumerateCaptureDevices(void);

// Returns the current system-default capture device name (whatever OpenAL
// will pick when NULL is passed to alcCaptureOpenDevice), or NULL if
// ALC_EXT_CAPTURE is not available. Pointer is owned by OpenAL.
const ALCchar *QAL_GetDefaultCaptureDevice(void);

// true when the sound backend is riding the OS default device (al_device empty),
// i.e. the user has NOT pinned a specific output device.  Used by the live
// default-device follow (s_auto_device) to know it may retarget on an OS switch.
bool QAL_UsingDefaultDevice(void);

/* Q2PRO-X 1.6 Final HF1 - provider selection (see qal.c). */
typedef enum {
    QAL_KIND_NONE,
    QAL_KIND_SOFT,      // bundled soft_oal.dll next to the game
    QAL_KIND_LOCAL,     // a player's OpenAL32.dll next to the game
    QAL_KIND_SYSTEM,    // the Windows OpenAL32.dll router
    QAL_KIND_TEST,      // al_test_library developer override
    QAL_KIND_BRIDGE,    // the optional 32-bit audio helper
} qal_kind_t;

typedef struct {
    qal_kind_t  kind;
    char        module_path[MAX_OSPATH];
    unsigned    pe_machine;
    char        file_version[32];
    char        drivers[512];           // implementation DLLs a router loaded
    char        device[256];            // the device actually open
    char        requested_device[256];  // set when a saved device was missing
    bool        device_fallback;
    bool        attrs_rejected;         // context created with driver defaults
} qal_active_t;

typedef struct {
    qal_kind_t  kind;
    char        path[MAX_OSPATH];
    char        reason[160];
} qal_candidate_result_t;

typedef struct {
    int                     provider;   // al_provider at selection
    qal_kind_t              effective;  // what actually started (NONE = no OpenAL)
    int                     count;
    qal_candidate_result_t  results[8];
    char                    note[384];
    bool                    fallback_from_bridge;
} qal_selection_t;

#define QAL_RESULT_FAIL     -1  // no provider; the caller may use the software engine
#define QAL_RESULT_PENDING  -2  // the 32-bit helper is starting; try again when ready
#define QAL_RESULT_STOPPED  -3  // 32-bit helper failed with native fallback off

/* Called after a provider has a current context; allocates the caller's
 * minimum working resources.  Returning false rejects the provider, which is
 * then released completely before the next candidate is tried. */
typedef bool (*qal_accept_t)(char *err, size_t errlen);

void QAL_RegisterCvars(void);
#ifdef _WIN32
typedef enum {
    QAL_CONFIG_SAME,
    QAL_CONFIG_DISTINCT,
    QAL_CONFIG_UNKNOWN,
} qal_config_match_t;

qal_config_match_t QAL_CompareUserConfig(const char *path);
#endif
int QAL_Init(qal_accept_t accept);
void QAL_Shutdown(void);
int QAL_GetSampleRate(void);
int QAL_RequestedFrequency(void);
void QAL_BuildAttrs(int *attrs, int max);
int QAL_LastResult(void);
bool QAL_RequestIsExplicit(void);
bool QAL_RunningMatchesChoice(void);
const char *QAL_GetDeviceList(void);
const char *QAL_KindName(qal_kind_t kind);
const char *QAL_ProviderName(int provider);
const char *QAL_MachineName(unsigned machine);
const char *QAL_CaptureOrigin(void);
const qal_active_t *QAL_Active(void);
const qal_selection_t *QAL_Selection(void);
void QAL_LatchBridgeFailure(const char *reason);
void QAL_ClearBridgeFailure(void);
const char *QAL_BridgeFailure(void);
/* HF1 round 7: the driver choice changed - sound/main.c restarts sound once
 * from S_Update (never during a map load or registration). */
void S_DriverChoiceChanged(void);
