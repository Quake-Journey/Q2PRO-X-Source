/*
Copyright (C) 2010 Andrey Nazarov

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

#include "sound.h"
#include "../ghost.h"
#include "../voicechat.h"   /* HF1 round 6: VC_WantsSoundSources */
#include <pthread.h>
#include "qal.h"
#include "qal_bridge.h"

#if defined(_WIN32)
// Live OS default-device follow (PO 2026-07-10): query the Windows default render
// endpoint via WASAPI so we detect a system output switch that OpenAL Soft's cached
// device string does not reflect.  LEAN + NOMINMAX keep windows.h from polluting
// the rest of this (cross-platform) file; COBJMACROS gives the C interface helpers.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <objbase.h>        // CoInitializeEx / CoUninitialize / CoCreateInstance
#include <mmdeviceapi.h>    // IMMDeviceEnumerator (WASAPI default-endpoint query)
#endif

// translates from AL coordinate system to quake
#define AL_UnpackVector(v)  -v[1],v[2],-v[0]
#define AL_CopyVector(a,b)  ((b)[0]=-(a)[1],(b)[1]=(a)[2],(b)[2]=-(a)[0])

// OpenAL implementation should support at least this number of sources
#define MIN_CHANNELS    16
/* HF1 round 5: sources kept free for voice chat (one per participant,
 * VC_MAX_PARTICIPANTS in voicechat.c). */
#define AL_VOICE_RESERVE    32

static cvar_t       *al_merge_looping;
static cvar_t       *al_profile;
static cvar_t       *al_resampler;      // AL_SOFT_source_resampler name
static ALint         s_resampler_index; // resolved runtime index (-1 = not set)
static cvar_t       *al_reverb;         // canonical room-acoustics toggle
static cvar_t       *al_eax;            // backward-compat alias for al_reverb
static cvar_t       *al_reverb_lerp_time;   // preset transition duration (seconds)
static cvar_t       *al_eax_preset;     // -1=auto, 0-6=manual room class
static cvar_t       *al_eax_wet;        // world reverb send level
static cvar_t       *al_eax_local_wet;  // local first-person reverb send level
static cvar_t       *al_eax_occlusion;  // 0/1 direct-path lowpass for blocked sources
static cvar_t       *al_eax_explosion_wet; // explosion reverb send level
static cvar_t       *al_eax_explosion_decay; // explosion decay multiplier
static cvar_t       *al_eax_explosion_late;  // explosion late reverb multiplier
static cvar_t       *al_eax_transport_wet;   // transport/looping emitter reverb send
static cvar_t       *al_eax_debug;      // 0/1 debug prints
// Post-preset user tuning multipliers (Phase 3)
static cvar_t       *al_reverb_reflections;  // multiplier for flReflectionsGain
static cvar_t       *al_reverb_late;         // multiplier for flLateReverbGain
static cvar_t       *al_reverb_decay;        // multiplier for flDecayTime
static cvar_t       *al_reverb_delay;        // multiplier for flReflectionsDelay + flLateReverbDelay
static cvar_t       *al_reverb_hf;           // multiplier for flGainHF
static cvar_t       *al_reverb_diffusion;    // multiplier for flDiffusion
static cvar_t       *al_sound_profile;       // 0=custom, 1=competitive, 2=balanced, 3=immersive, 4=cinematic, 5=cathedral

// Sound profile system — guard flag to prevent recursion during profile apply.
static bool          s_profile_applying;

// Auto snd_restart: queue at most one restart per frame when a restart-requiring cvar changes.
static bool          s_restart_queued;
static bool          s_binaural_applying;    // forward ref — defined below with binaural system

static void AL_QueueRestart(void)
{
    if (s_restart_queued || s_profile_applying || s_binaural_applying)
        return;
    s_restart_queued = true;
    /* HF1 round 8: through the sound module's single restart request, so a
     * setting that also carries CVAR_SOUND restarts sound once, not twice. */
    S_RequestSoundRestart();
}

// Extra cvar refs for auto-restart (registered elsewhere, grabbed in AL_Init).
static cvar_t       *s_enable_ref;
static cvar_t       *s_khz_ref;
static cvar_t       *s_sampleformat_ref;

// PO 2026-07-10 — live OS default-device follow.  When s_auto_device is on and
// we are riding the OS default output (al_device empty), poll the Windows default
// RENDER endpoint ~1/sec and snd_restart onto it when it changes (headphones<->
// speakers swap, USB DAC unplug, etc.) so the user never has to type snd_restart.
static cvar_t       *s_auto_device_ref;
static char          al_default_dev[128];   // current OS default RENDER endpoint id (utf8)
static unsigned      al_dev_check_ms;        // last poll time (Sys_Milliseconds)
static bool          al_dev_restart_pending; // a follow-triggered snd_restart is in flight
static bool          al_dev_last_query_ok;   // last endpoint query returned a valid id
static long          al_dev_last_status;     // last endpoint query HRESULT (0 on non-Win32)
static char          al_dev_last_fail[64];   // short last-failure note for `soundinfo`

#if defined(_WIN32)
/* Well-known WASAPI GUIDs, defined inline so no extra import lib is needed
 * (ole32 is already linked — see meson.build). */
static const GUID q_CLSID_MMDeviceEnumerator =
    { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID q_IID_IMMDeviceEnumerator =
    { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };

// ONE IMMDeviceEnumerator for the whole OpenAL lifetime: created at AL_Init,
// released at AL_Shutdown.  Each poll only calls GetDefaultAudioEndpoint + GetId
// on it, instead of re-running CoCreateInstance every second.
static IMMDeviceEnumerator *al_mmdev_enum;
// True ONLY when OUR CoInitializeEx succeeded (S_OK / S_FALSE) and therefore must
// be balanced by CoUninitialize at shutdown.  RPC_E_CHANGED_MODE means COM was
// already initialized in another apartment by someone else — we ride that without
// balancing (never CoUninitialize what we did not CoInitialize).
static bool                 al_com_inited;

// Own COM on this (sound/main) thread and create the persistent WASAPI endpoint
// enumerator once.  Called from AL_Init.
static void AL_InitDefaultDeviceWatch(void)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr))
        al_com_inited = true;               // S_OK or S_FALSE — we own this init
    else if (hr != RPC_E_CHANGED_MODE)
        return;                             // COM unavailable — leave watch disabled
    // else RPC_E_CHANGED_MODE: someone already CoInitialize'd another apartment on
    // this thread; proceed WITHOUT balancing (do not CoUninitialize their init).

    hr = CoCreateInstance(&q_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &q_IID_IMMDeviceEnumerator, (void **)&al_mmdev_enum);
    if (FAILED(hr))
        al_mmdev_enum = NULL;
}

// Release the enumerator and, only if WE initialized COM, balance CoUninitialize.
// Called from AL_Shutdown.
static void AL_ShutdownDefaultDeviceWatch(void)
{
    if (al_mmdev_enum) {
        IMMDeviceEnumerator_Release(al_mmdev_enum);
        al_mmdev_enum = NULL;
    }
    if (al_com_inited) {
        CoUninitialize();
        al_com_inited = false;
    }
}

// Returns the current Windows default RENDER (playback) endpoint id from the
// persistent enumerator.  Unlike OpenAL Soft's cached default-device string, this
// reflects a live Windows output switch (headphones<->speakers, DAC unplug, "Set
// as default" in the mixer).  Role = eMultimedia (NOT eConsole): the bundled
// OpenAL Soft WASAPI backend opens its default endpoint with eRender/eMultimedia
// (subprojects/openal-soft-1.23.1/alc/backends/wasapi.cpp:322 and :852), so we
// must observe the same role or we would watch the wrong device.
static bool AL_GetOSDefaultDeviceId(char *out, size_t sz)
{
    if (!out || sz == 0)
        return false;
    out[0] = 0;
    if (!al_mmdev_enum)
        return false;

    bool ok = false;
    IMMDevice *dev = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(al_mmdev_enum,
                                                             eRender, eMultimedia, &dev);
    al_dev_last_status = (long)hr;
    if (SUCCEEDED(hr) && dev) {
        LPWSTR id = NULL;
        hr = IMMDevice_GetId(dev, &id);
        if (SUCCEEDED(hr) && id) {
            if (WideCharToMultiByte(CP_UTF8, 0, id, -1, out, (int)sz, NULL, NULL) > 0) {
                out[sz - 1] = 0;
                ok = (out[0] != 0);
            }
            CoTaskMemFree(id);
        }
        IMMDevice_Release(dev);
    }
    return ok;
}
#else
static void AL_InitDefaultDeviceWatch(void) { }
static void AL_ShutdownDefaultDeviceWatch(void) { }
static bool AL_GetOSDefaultDeviceId(char *out, size_t sz)
{
    if (out && sz) out[0] = 0;
    al_dev_last_status = 0;
    return false;   // live device follow is Windows-only for now
}
#endif

static void AL_CaptureDefaultDeviceName(void)
{
    al_dev_last_query_ok = AL_GetOSDefaultDeviceId(al_default_dev, sizeof(al_default_dev));
    if (!al_dev_last_query_ok)
        al_default_dev[0] = 0;
}

static void AL_CheckDeviceSwitch(void)
{
    if (!s_auto_device_ref || !s_auto_device_ref->integer)
        return;
    if (!QAL_UsingDefaultDevice())   // user pinned a specific al_device — leave it
        return;
    unsigned now = Sys_Milliseconds();
    if (now - al_dev_check_ms < 1000)
        return;
    al_dev_check_ms = now;

    char cur[128];
    if (!AL_GetOSDefaultDeviceId(cur, sizeof(cur))) {
        // cannot query (non-Windows / COM unavailable / endpoint error) — record
        // the failure for `soundinfo` and leave the running device alone.
        al_dev_last_query_ok = false;
        Q_strlcpy(al_dev_last_fail, "default-endpoint query returned no id",
                  sizeof(al_dev_last_fail));
        return;
    }
    al_dev_last_query_ok = true;
    if (al_default_dev[0] == 0) {   // first successful read — just remember it
        Q_strlcpy(al_default_dev, cur, sizeof(al_default_dev));
        return;
    }
    if (strcmp(cur, al_default_dev) != 0) {
        // Do NOT commit `al_default_dev = cur` here (at detection time).  Commit
        // only AFTER a confirmed reopen, in AL_CaptureDefaultDeviceName() from
        // AL_Init(), so `al_default_dev` always names the endpoint that is truly
        // open.  If this reopen fails, `al_default_dev` keeps the old value and
        // the switch is re-detected on the next successful init — and a switch
        // BACK is always detected too.
        // Guard: queue at most ONE follow-restart; don't re-queue every second
        // while a restart is already in flight.  al_dev_restart_pending is
        // cleared on every teardown (AL_Shutdown) and on a successful AL_Init.
        if (!al_dev_restart_pending) {
            al_dev_restart_pending = true;
            Com_Printf("Sound: Windows default output device changed; following it.\n");
            AL_QueueRestart();
            // Arm the dead-audio recovery retry (main.c): if this reopen fails
            // (rapid double switch mid-transition), S_Update re-queues the
            // restart on a backoff even though AL_Update can't run while dead.
            S_RequestDeviceFollowRestart();
        }
    }
}

/* HF1 round 5 qualification fixture (snd_hf1_follow, with snd_qualification
 * only): the follow-restart a changed Windows default device starts, without
 * changing the PO's real default device. */
void AL_HF1FollowFixture(void)
{
    if (s_started != SS_OAL || al_dev_restart_pending)
        return;
    al_dev_restart_pending = true;
    Com_Printf("Sound: Windows default output device changed; following it. (HF1 fixture)\n");
    AL_QueueRestart();
    S_RequestDeviceFollowRestart();
}

// Binaural system.
static cvar_t       *al_binaural;            // 0=off, 1=auto, 2=on
static cvar_t       *al_binaural_profile;    // 0=custom, 1=default, 2=auto, 3=deep, 4=cinematic
static cvar_t       *al_binaural_encoding;   // 0=auto, 1=basic, 2=hrtf, 3=uhj
static cvar_t       *al_binaural_hrtf_mode;  // 0=default, 1=full, 2=ambi1, 3=ambi2, 4=ambi3
static cvar_t       *al_binaural_hrtf_size;  // 0=runtime default, 32, 64
static cvar_t       *al_binaural_crossfeed;  // 0..6 maps to OpenAL Soft cf_level
static cvar_t       *al_hrtf_compat;         // local ref to al_hrtf for sync
static bool          s_binaural_syncing;     // guard flag for al_hrtf ↔ al_binaural sync

// Profile recipe: values for all managed cvars.
typedef struct {
    int     reverb;
    int     eax_preset;
    float   lerp_time;
    float   wet;
    float   local_wet;
    int     occlusion;
    float   explosion_wet;
    float   explosion_decay;
    float   explosion_late;
    float   transport_wet;
    float   reflections;
    float   late;
    float   decay;
    float   delay;
    float   hf;
    float   diffusion;
} sound_profile_recipe_t;

#define NUM_SOUND_PROFILES 5

static const sound_profile_recipe_t s_profile_recipes[NUM_SOUND_PROFILES] = {
    // 1 = Competitive
    { 1, -1, 1.0f, 0.45f, 0.04f, 1, 0.80f, 1.20f, 1.10f, 0.30f, 0.80f, 0.75f, 0.85f, 1.00f, 1.10f, 0.95f },
    // 2 = Balanced
    { 1, -1, 2.0f, 0.80f, 0.08f, 1, 1.00f, 1.75f, 1.35f, 0.55f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f },
    // 3 = Immersive
    { 1, -1, 2.5f, 0.95f, 0.12f, 1, 1.00f, 2.10f, 1.55f, 0.70f, 1.20f, 1.20f, 1.15f, 1.05f, 0.95f, 1.10f },
    // 4 = Cinematic
    { 1, -1, 3.0f, 1.00f, 0.18f, 1, 1.00f, 2.60f, 1.80f, 0.85f, 1.40f, 1.50f, 1.35f, 1.10f, 0.90f, 1.20f },
    // 5 = Cathedral
    { 1, -1, 4.0f, 1.00f, 0.25f, 1, 1.00f, 3.00f, 2.00f, 0.90f, 1.60f, 1.80f, 3.50f, 1.20f, 0.75f, 1.50f },
};

/* Forward declarations for the live-refresh hook at the bottom
 * of AL_ApplySoundProfile.  Definitions live further down in the
 * file alongside the per-cvar callbacks that normally drive
 * these.  s_room_active is also declared further down. */
static void AL_RebuildCurrentPreset(bool reclassify);
static void AL_ApplyWorldWet(void);
static void AL_ApplyLocalWet(void);
static void AL_ApplyExplosionWet(void);
static void AL_ApplyTransportWet(void);
static void AL_LoadExplosionPreset(const EFXEAXREVERBPROPERTIES *tuned_room);
static EFXEAXREVERBPROPERTIES   s_room_active;

// Apply a sound profile recipe to all managed cvars.
static void AL_ApplySoundProfile(int profile)
{
    if (profile < 1 || profile > NUM_SOUND_PROFILES)
        return;

    const sound_profile_recipe_t *r = &s_profile_recipes[profile - 1];

    s_profile_applying = true;

    int old_reverb = al_reverb->integer;

    Cvar_SetInteger(al_reverb,          r->reverb,          FROM_CODE);
    Cvar_SetInteger(al_eax_preset,      r->eax_preset,      FROM_CODE);
    Cvar_Set("al_reverb_lerp_time",     va("%.1f", r->lerp_time));
    Cvar_Set("al_eax_wet",              va("%.2f", r->wet));
    Cvar_Set("al_eax_local_wet",        va("%.2f", r->local_wet));
    Cvar_SetInteger(al_eax_occlusion,   r->occlusion,       FROM_CODE);
    Cvar_Set("al_eax_explosion_wet",    va("%.2f", r->explosion_wet));
    Cvar_Set("al_eax_explosion_decay",  va("%.2f", r->explosion_decay));
    Cvar_Set("al_eax_explosion_late",   va("%.2f", r->explosion_late));
    Cvar_Set("al_eax_transport_wet",    va("%.2f", r->transport_wet));
    Cvar_Set("al_reverb_reflections",   va("%.2f", r->reflections));
    Cvar_Set("al_reverb_late",          va("%.2f", r->late));
    Cvar_Set("al_reverb_decay",         va("%.2f", r->decay));
    Cvar_Set("al_reverb_delay",         va("%.2f", r->delay));
    Cvar_Set("al_reverb_hf",            va("%.2f", r->hf));
    Cvar_Set("al_reverb_diffusion",     va("%.2f", r->diffusion));

    s_profile_applying = false;

    // If al_reverb toggled, auto-restart sound.
    if (r->reverb != old_reverb)
        AL_QueueRestart();

    /* Q2PRO-X 2026-05-01 — force a live reverb rebuild after the
     * profile apply.  Without this the menu's "Sound profile"
     * dropdown changed values but didn't re-shape the active
     * reverb effect until the user manually ran
     * `al_reverb_reload`.  Root cause: `Cvar_Set` /
     * `Cvar_SetInteger` with `FROM_CODE` skips the var->changed
     * callback (see `change_string_value` in src/common/cvar.c),
     * so the per-cvar live callbacks (al_reverb_shaping_changed
     * → AL_RebuildCurrentPreset, al_eax_wet_changed →
     * AL_ApplyWorldWet, etc.) never fired during profile apply.
     *
     * Synthesise the live refresh manually here.  Skip when
     * al_reverb is off (no reverb to rebuild) or al_reverb
     * toggle just queued a restart (the restart will rebuild
     * everything from scratch on init). */
    if (al_reverb && al_reverb->integer && r->reverb == old_reverb) {
        AL_RebuildCurrentPreset(true);
        AL_ApplyWorldWet();
        AL_ApplyLocalWet();
        AL_ApplyExplosionWet();
        AL_ApplyTransportWet();
        AL_LoadExplosionPreset(&s_room_active);
    }
}

// Mark profile as custom when a managed cvar is manually changed.
static void AL_MarkProfileDirty(void)
{
    if (s_profile_applying)
        return;
    if (al_sound_profile && al_sound_profile->integer != 0)
        Cvar_SetInteger(al_sound_profile, 0, FROM_CODE);
}

// Called when al_sound_profile itself changes.
static void al_sound_profile_changed(cvar_t *self)
{
    if (self->integer >= 1 && self->integer <= NUM_SOUND_PROFILES)
        AL_ApplySoundProfile(self->integer);
}

// =========================================================================
// Binaural profile system
// =========================================================================

static void AL_WriteBinauralConfig(void);

typedef struct {
    int     binaural;   // al_binaural value
    int     encoding;   // al_binaural_encoding value
    int     hrtf_mode;  // al_binaural_hrtf_mode value
    int     hrtf_size;  // al_binaural_hrtf_size value
    int     crossfeed;  // al_binaural_crossfeed value
} binaural_profile_recipe_t;

#define NUM_BINAURAL_PROFILES 4

static const binaural_profile_recipe_t s_binaural_recipes[NUM_BINAURAL_PROFILES] = {
    // 1 = default: safe normal headphone 3D, clear localization
    { 2, 2, 1, 0, 0 },
    // 2 = auto: trust runtime defaults
    { 1, 0, 0, 0, 0 },
    // 3 = deep: more enveloping, less precise
    { 2, 2, 3, 0, 0 },
    // 4 = cinematic: most spacious / diffuse
    { 2, 2, 4, 0, 0 },
};

static void AL_ApplyBinauralProfile(int profile)
{
    if (profile < 1 || profile > NUM_BINAURAL_PROFILES)
        return;

    const binaural_profile_recipe_t *r = &s_binaural_recipes[profile - 1];

    s_binaural_applying = true;

    Cvar_SetInteger(al_binaural,           r->binaural,  FROM_CODE);
    Cvar_SetInteger(al_binaural_encoding,  r->encoding,  FROM_CODE);
    Cvar_SetInteger(al_binaural_hrtf_mode, r->hrtf_mode, FROM_CODE);
    Cvar_SetInteger(al_binaural_hrtf_size, r->hrtf_size, FROM_CODE);
    Cvar_SetInteger(al_binaural_crossfeed, r->crossfeed, FROM_CODE);

    s_binaural_applying = false;

    AL_WriteBinauralConfig();
    AL_QueueRestart();
}

static void AL_MarkBinauralProfileDirty(void)
{
    if (s_binaural_applying)
        return;
    if (al_binaural_profile && al_binaural_profile->integer != 0)
        Cvar_SetInteger(al_binaural_profile, 0, FROM_CODE);
}

static void al_binaural_profile_changed(cvar_t *self)
{
    if (self->integer >= 1 && self->integer <= NUM_BINAURAL_PROFILES)
        AL_ApplyBinauralProfile(self->integer);
}

// Managed binaural cvar changed → mark profile as custom + update config + restart.
static void al_binaural_managed_changed(cvar_t *self)
{
    AL_MarkBinauralProfileDirty();
    AL_WriteBinauralConfig();
    AL_QueueRestart();
}

// al_binaural ↔ al_hrtf sync (like al_reverb ↔ al_eax).
static void al_binaural_changed(cvar_t *self)
{
    AL_MarkBinauralProfileDirty();
    AL_WriteBinauralConfig();
    AL_QueueRestart();
    if (s_binaural_syncing)
        return;
    s_binaural_syncing = true;
    if (al_hrtf_compat)
        Cvar_SetInteger(al_hrtf_compat, self->integer, FROM_CODE);
    s_binaural_syncing = false;
}

static void al_hrtf_compat_changed(cvar_t *self)
{
    AL_QueueRestart();
    if (s_binaural_syncing)
        return;
    s_binaural_syncing = true;
    if (al_binaural)
        Cvar_SetInteger(al_binaural, self->integer, FROM_CODE);
    s_binaural_syncing = false;
}

// =========================================================================
// al_binaural_info command
// =========================================================================

static const char *AL_HRTFStatusName(int status)
{
    switch (status) {
    case 0x0000: return "disabled";
    case 0x0001: return "enabled";
    case 0x0002: return "denied";
    case 0x0003: return "required";
    case 0x0004: return "headphones detected";
    case 0x0005: return "unsupported format";
    default:     return "unknown";
    }
}

static const char *AL_OutputModeName(int mode)
{
    switch (mode) {
    case 0x19AE: return "stereo basic";
    case 0x19AF: return "stereo UHJ";
    case 0x19B2: return "stereo HRTF";
    default:
        if (mode == 0)
            return "unavailable";
        return va("other (%#x)", mode);
    }
}

static void AL_BinauralInfo_f(void)
{
    static const char *enc_names[] = { "auto", "basic", "hrtf", "uhj" };
    static const char *bin_names[] = { "off", "auto", "on" };
    static const char *hrtf_mode_names[] = { "default", "full", "ambi1", "ambi2", "ambi3" };

    Com_Printf("--- Binaural Info ---\n");
    const char *renderer = qalGetString(AL_RENDERER);
    Com_Printf("OpenAL vendor:     %s\n", qalGetString(AL_VENDOR));
    Com_Printf("OpenAL renderer:   %s\n", renderer);
    Com_Printf("OpenAL version:    %s\n", qalGetString(AL_VERSION));
    Com_Printf("Bundled soft_oal:  %s\n",
               (renderer && Q_stristr(renderer, "OpenAL Soft")) ? "yes (OpenAL Soft)" : "no (external)");

    // Extension support.
    Com_Printf("ALC_SOFT_HRTF:        %s\n", qal_hrtf_ext ? "yes" : "no");
    Com_Printf("ALC_SOFT_output_mode: %s\n", qal_output_mode_ext ? "yes" : "no");

    // Requested state.
    int b = al_binaural ? Q_clip(al_binaural->integer, 0, 2) : 0;
    int e = al_binaural_encoding ? Q_clip(al_binaural_encoding->integer, 0, 3) : 0;
    int hm = al_binaural_hrtf_mode ? Q_clip(al_binaural_hrtf_mode->integer, 0, 4) : 0;
    Com_Printf("al_binaural:          %d (%s)\n", b, bin_names[b]);
    Com_Printf("al_binaural_encoding: %d (%s)\n", e, enc_names[e]);
    Com_Printf("al_binaural_hrtf_mode: %d (%s)\n", hm, hrtf_mode_names[hm]);
    Com_Printf("al_binaural_hrtf_size: %d\n", al_binaural_hrtf_size ? al_binaural_hrtf_size->integer : 0);
    Com_Printf("al_binaural_crossfeed: %d\n", al_binaural_crossfeed ? al_binaural_crossfeed->integer : 0);

    // Actual runtime state.
    Com_Printf("HRTF status:       %s\n", AL_HRTFStatusName(qal_hrtf_status));
    Com_Printf("Output mode:       %s\n", AL_OutputModeName(qal_output_mode));
    Com_Printf("---------------------\n");
}

// =========================================================================
// App-local alsoft.ini writer (Phase 4)
// =========================================================================

static void AL_WriteBinauralConfig(void)
{
    static const char *hrtf_mode_keys[] = { NULL, "full", "ambi1", "ambi2", "ambi3" };
    char path[MAX_OSPATH];

    const char *root = sys_homedir && *sys_homedir->string ? sys_homedir->string : sys_basedir->string;
    if (Q_concat(path, sizeof(path), root, "/alsoft.ini") >= sizeof(path)) {
        Com_WPrintf("al_binaural: config path is too long\n");
        return;
    }
#ifdef _WIN32
    qal_config_match_t match = QAL_CompareUserConfig(path);
    if (match == QAL_CONFIG_UNKNOWN)
        return;
    bool user_config = match == QAL_CONFIG_SAME;
    if (user_config) {
        Com_Printf("al_binaural: keeping user OpenAL config %s\n", path);
        return;
    }
#endif

    FILE *f = fopen(path, "w");
    if (!f) {
        Com_WPrintf("al_binaural: cannot write %s\n", path);
        return;
    }

    fprintf(f, "# Generated by Q2PRO-X binaural system.\n");
    fprintf(f, "# Do not edit manually — managed by al_binaural_* cvars.\n");
    fprintf(f, "# Delete this file to restore OpenAL Soft defaults.\n\n");

    fprintf(f, "[general]\n");

    // hrtf-mode
    int hm = al_binaural_hrtf_mode ? Q_clip(al_binaural_hrtf_mode->integer, 0, 4) : 0;
    if (hm >= 1 && hm <= 4)
        fprintf(f, "hrtf-mode = %s\n", hrtf_mode_keys[hm]);

    // hrtf-size
    int hs = al_binaural_hrtf_size ? al_binaural_hrtf_size->integer : 0;
    if (hs > 0)
        fprintf(f, "hrtf-size = %d\n", hs);

    // cf_level (crossfeed)
    int cf = al_binaural_crossfeed ? Q_clip(al_binaural_crossfeed->integer, 0, 6) : 0;
    fprintf(f, "cf_level = %d\n", cf);

    // stereo-mode
    int binaural = al_binaural ? al_binaural->integer : 0;
    if (binaural >= 2)
        fprintf(f, "stereo-mode = headphones\n");

    // stereo-encoding
    int enc = al_binaural_encoding ? al_binaural_encoding->integer : 0;
    switch (enc) {
    case 1: fprintf(f, "stereo-encoding = basic\n"); break;
    case 2: fprintf(f, "stereo-encoding = hrtf\n");  break;
    case 3: fprintf(f, "stereo-encoding = uhj\n");   break;
    }

    /* Q2PRO-X 2026-05-22 — request OpenAL Soft to allow up to
     * MAX_CHANNELS (= 512) simultaneous sources, so that the
     * `s_maxchannels` cvar can actually go beyond the OpenAL Soft
     * default (256, of which 255 are game-usable after the stream
     * channel).  Without this line PO smoke showed driver-limit
     * 255 even when `s_maxchannels 512`.  Game side still caps at
     * the cvar value, so this just lifts the driver ceiling — no
     * harm at lower cvar settings. */
    fprintf(f, "sources = %d\n", MAX_CHANNELS);

    bool failed = ferror(f);
    if (fclose(f) != 0 || failed) {
        Com_WPrintf("al_binaural: cannot finish writing %s\n", path);
        return;
    }
    Com_Printf("Wrote %s (snd_restart to apply).\n", path);
}

static ALuint       s_srcnums[MAX_CHANNELS];
static float        s_feedback_max_gain = 1.0f;

static float AL_ProbeFeedbackMaxGain(ALuint src)
{
    // OpenAL Soft permits amplification above one; older drivers may not.
    // Probe once without a buffer/playback and restore the reusable source.
    qalGetError();
    qalSourcef(src, AL_MAX_GAIN, 2.0f);
    bool supported = qalGetError() == AL_NO_ERROR;
    qalSourcef(src, AL_MAX_GAIN, 1.0f);
    return supported ? 2.0f : 1.0f;
}

static void AL_SetChannelGain(ALuint src, weapon_sound_group_t group, float gain)
{
    // The feedback slider maps 50 to unity and 100 to twice the amplitude.
    // AL_GAIN alone is capped before listener/master gain is applied.
    qalSourcef(src, AL_MAX_GAIN, group == WSG_HITSOUND ? s_feedback_max_gain : 1.0f);
    qalSourcef(src, AL_GAIN, gain);
}
static ALuint       s_stream;
static ALuint       s_stream_buffers;
/* What the music module asked for, and what the map-load ramp says, kept
 * apart so that neither can undo the other.  A submission used to write the
 * ramped volume straight into AL_GAIN, which meant every batch briefly
 * fought the fade. */
static float s_stream_volume = 1.0f;
static float s_stream_fade = 1.0f;

/* Guards the volume/fade pair and the AL call it drives.  It matters only
 * when the optional map-load fade worker is running - see s_q2px_fade_thread,
 * which is OFF by default - and with the worker off this is uncontended.
 *
 * A wider lock over every stream operation was tried and reverted: with no
 * second thread it buys nothing, and untested locking in the default path is
 * risk without benefit.  If the worker is ever turned back on by default, that
 * is the first thing to reconsider. */
static pthread_mutex_t s_stream_gain_lock = PTHREAD_MUTEX_INITIALIZER;

static void AL_ApplyStreamGain_(void)
{
    pthread_mutex_lock(&s_stream_gain_lock);
    /* HF1 R5: natively the same qalSourcef; with the 32-bit helper an atomic
     * side channel, because the fade worker calls this while the main thread
     * (the only producer of the helper's command ring) is stalled. */
    if (s_stream)
        QAL_SetStreamGain(s_stream, s_stream_volume * s_stream_fade);
    pthread_mutex_unlock(&s_stream_gain_lock);
}

static bool         s_stream_paused;
static unsigned     s_stream_underruns;     // HF1: starved-stream restarts (soundinfo)
static bool         s_stream_running;       // played since the last explicit stop/drop
static bool         s_loop_points;
static bool         s_source_spatialize;
static ALuint       s_framecount;
static ALint        s_merge_looping_minval;

static ALuint       s_underwater_filter;
static bool         s_underwater_flag;

// -----------------------------------------------------------------------
// Room acoustics (al_reverb / al_eax 1)
// -----------------------------------------------------------------------

// Room class enum
typedef enum {
    ROOM_GENERIC    = 0,  // generic indoor fallback
    ROOM_SMALL      = 1,  // small room
    ROOM_MEDIUM     = 2,  // medium stone room
    ROOM_LARGE_HALL = 3,  // concert hall / arena
    ROOM_CORRIDOR   = 4,  // stone corridor / tunnel
    ROOM_OUTDOOR    = 5,  // open plain / outdoor
    ROOM_UNDERWATER = 6,  // underwater
    ROOM_COUNT      = 7
} room_class_t;

// Conservative explosion sound classifier (whitelist).
static bool AL_IsExplosionSfx(const char *name)
{
    if (!name) return false;
    // Known Q2 explosion/impact sounds.
    static const char *const explosion_stems[] = {
        "weapons/rocklx1a",     // rocket explosion
        "weapons/grenlx1a",     // grenade explosion
        "weapons/xpld_wat",     // underwater explosion
        "weapons/bfg__x1b",    // BFG explosion
    };
    for (int i = 0; i < q_countof(explosion_stems); i++) {
        if (Q_stristr(name, explosion_stems[i]))
            return true;
    }
    return false;
}

// Transport / looping-world-emitter classifier.
// Routes sustained world-positioned emitters (movers, hums, machinery) to transport slot.
static bool AL_IsTransportEmitter(const channel_t *ch)
{
    // Autosounds (entity loop sounds) are the primary transport signal.
    if (ch->autosound)
        return true;
    return false;
}

// Acoustic material enum — local to room acoustics, does not touch BSP/footstep system.
typedef enum {
    AMAT_UNKNOWN,
    AMAT_STONE,
    AMAT_METAL,
    AMAT_WOOD,
    AMAT_SEWER,
    AMAT_DIRT,
    AMAT_WATER,
} amat_t;

static const char *const s_amat_names[] = {
    "unknown", "stone", "metal", "wood", "sewer", "dirt", "water"
};

// Determine acoustic material from mtexinfo_t.
// Priority: real .mat data > conservative texture-name fallback.
static amat_t AL_GetAcousticMaterial(const mtexinfo_t *ti)
{
    const char *s;

    // 1. Check real .mat data first.
    if (ti->material[0]) {
        s = ti->material;
        if (!Q_stricmp(s, "metal") || !Q_stricmp(s, "iron"))   return AMAT_METAL;
        if (!Q_stricmp(s, "stone") || !Q_stricmp(s, "rock"))   return AMAT_STONE;
        if (!Q_stricmp(s, "wood"))                              return AMAT_WOOD;
        if (!Q_stricmp(s, "sewer") || !Q_stricmp(s, "slime"))  return AMAT_SEWER;
        if (!Q_stricmp(s, "dirt")  || !Q_stricmp(s, "sand"))   return AMAT_DIRT;
        if (!Q_stricmp(s, "water"))                             return AMAT_WATER;
        if (!Q_stricmp(s, "ladder"))                            return AMAT_METAL;
        return AMAT_UNKNOWN;
    }

    // 2. Texture-name fallback (conservative substring matching).
    s = ti->name;
    if (!s || !s[0])
        return AMAT_UNKNOWN;

    if (Q_stristr(s, "metal") || Q_stristr(s, "iron") || Q_stristr(s, "pipe") || Q_stristr(s, "grate"))
        return AMAT_METAL;
    if (Q_stristr(s, "sewer") || Q_stristr(s, "slime") || Q_stristr(s, "waste"))
        return AMAT_SEWER;
    if (Q_stristr(s, "stone") || Q_stristr(s, "rock") || Q_stristr(s, "brick"))
        return AMAT_STONE;
    if (Q_stristr(s, "wood") || Q_stristr(s, "plank") || Q_stristr(s, "crate"))
        return AMAT_WOOD;
    if (Q_stristr(s, "dirt") || Q_stristr(s, "sand") || Q_stristr(s, "grass") || Q_stristr(s, "mud"))
        return AMAT_DIRT;
    if (Q_stristr(s, "water"))
        return AMAT_WATER;

    return AMAT_UNKNOWN;
}

// Internal preset indices — richer than public room classes.
typedef enum {
    IPRESET_GENERIC,        // EFX_REVERB_PRESET_GENERIC
    IPRESET_ROOM,           // EFX_REVERB_PRESET_ROOM
    IPRESET_STONEROOM,      // EFX_REVERB_PRESET_STONEROOM
    IPRESET_AUDITORIUM,     // EFX_REVERB_PRESET_AUDITORIUM
    IPRESET_CONCERTHALL,    // EFX_REVERB_PRESET_CONCERTHALL
    IPRESET_CAVE,           // EFX_REVERB_PRESET_CAVE
    IPRESET_HANGAR,         // EFX_REVERB_PRESET_HANGAR
    IPRESET_HALLWAY,        // EFX_REVERB_PRESET_HALLWAY
    IPRESET_STONECORRIDOR,  // EFX_REVERB_PRESET_STONECORRIDOR
    IPRESET_ALLEY,          // EFX_REVERB_PRESET_ALLEY
    IPRESET_FOREST,         // EFX_REVERB_PRESET_FOREST
    IPRESET_CITY,           // EFX_REVERB_PRESET_CITY
    IPRESET_MOUNTAINS,      // EFX_REVERB_PRESET_MOUNTAINS
    IPRESET_PLAIN,          // EFX_REVERB_PRESET_PLAIN
    IPRESET_SEWERPIPE,      // EFX_REVERB_PRESET_SEWERPIPE
    IPRESET_UNDERWATER,     // EFX_REVERB_PRESET_UNDERWATER
    IPRESET_COUNT
} ipreset_t;

static const EFXEAXREVERBPROPERTIES s_ipresets[IPRESET_COUNT] = {
    [IPRESET_GENERIC]       = EFX_REVERB_PRESET_GENERIC,
    [IPRESET_ROOM]          = EFX_REVERB_PRESET_ROOM,
    [IPRESET_STONEROOM]     = EFX_REVERB_PRESET_STONEROOM,
    [IPRESET_AUDITORIUM]    = EFX_REVERB_PRESET_AUDITORIUM,
    [IPRESET_CONCERTHALL]   = EFX_REVERB_PRESET_CONCERTHALL,
    [IPRESET_CAVE]          = EFX_REVERB_PRESET_CAVE,
    [IPRESET_HANGAR]        = EFX_REVERB_PRESET_HANGAR,
    [IPRESET_HALLWAY]       = EFX_REVERB_PRESET_HALLWAY,
    [IPRESET_STONECORRIDOR] = EFX_REVERB_PRESET_STONECORRIDOR,
    [IPRESET_ALLEY]         = EFX_REVERB_PRESET_ALLEY,
    [IPRESET_FOREST]        = EFX_REVERB_PRESET_FOREST,
    [IPRESET_CITY]          = EFX_REVERB_PRESET_CITY,
    [IPRESET_MOUNTAINS]     = EFX_REVERB_PRESET_MOUNTAINS,
    [IPRESET_PLAIN]         = EFX_REVERB_PRESET_PLAIN,
    [IPRESET_SEWERPIPE]     = EFX_REVERB_PRESET_SEWERPIPE,
    [IPRESET_UNDERWATER]    = EFX_REVERB_PRESET_UNDERWATER,
};

// Public room class → internal preset mapping.
// Auto classification may pick sub-presets within a class.
static const ipreset_t s_room_default_preset[ROOM_COUNT] = {
    [ROOM_GENERIC]    = IPRESET_GENERIC,
    [ROOM_SMALL]      = IPRESET_ROOM,
    [ROOM_MEDIUM]     = IPRESET_STONEROOM,
    [ROOM_LARGE_HALL] = IPRESET_CONCERTHALL,
    [ROOM_CORRIDOR]   = IPRESET_STONECORRIDOR,
    [ROOM_OUTDOOR]    = IPRESET_PLAIN,
    [ROOM_UNDERWATER] = IPRESET_UNDERWATER,
};

static const char *const s_room_names[ROOM_COUNT] = {
    "generic", "small_room", "medium_room", "large_hall",
    "corridor", "outdoor", "underwater"
};

// EFX objects
static ALuint   s_eax_effect;           // reverb effect object
static ALuint   s_eax_slot;             // world reverb aux slot
static ALuint   s_local_slot;           // local reverb aux slot (dual-slot mode, 0 if single)
static ALuint   s_explosion_slot;       // explosion reverb aux slot (triple-slot mode, 0 if unavail)
static ALuint   s_explosion_effect;     // derived explosion effect (Phase 6B, 0 = fallback to shared)
static ALuint   s_transport_slot;      // transport/looping emitter slot (quad-slot mode, 0 if unavail)
static ALuint   s_local_wet_filter;     // lowpass: fallback local wet (single-slot mode only)
static ALuint   s_occlusion_filter;     // lowpass: reduce level + HF (occluded sources)
static bool     s_eax_eaxreverb;        // true = AL_EFFECT_EAXREVERB, false = AL_EFFECT_REVERB

// Room state
static room_class_t             s_room_current;     // active room class
static EFXEAXREVERBPROPERTIES   s_room_active;      // currently applied params
static EFXEAXREVERBPROPERTIES   s_room_lerp_from;   // lerp start params
static EFXEAXREVERBPROPERTIES   s_room_lerp_to;     // lerp target params
static int                      s_room_lerp_start;  // cl.time when lerp began
static int                      s_room_lerp_end;    // cl.time when lerp done (0=idle)

// BSP probe state
#define AL_NUM_PROBES   14
// Named probe indices for readability.
#define PROBE_DOWN      0   // (0, 0, -1)
#define PROBE_UP        1   // (0, 0, +1)
// 2-7: elevated 45° ring
#define PROBE_FWD       8   // (+1, 0, 0) — world +X
#define PROBE_BACK      11  // (-1, 0, 0) — world -X
#define PROBE_LEFT      10  // (-0.5, +0.866, 0) — approx world +Y
#define PROBE_RIGHT     13  // (+0.5, -0.866, 0) — approx world -Y
static const vec3_t s_reverb_probes[AL_NUM_PROBES] = {
    {  0.00000000f,  0.00000000f, -1.00000000f },
    {  0.00000000f,  0.00000000f,  1.00000000f },
    {  0.70710677f,  0.00000000f,  0.70710677f },
    {  0.35355339f,  0.61237246f,  0.70710677f },
    { -0.35355344f,  0.61237246f,  0.70710677f },
    { -0.70710677f,  0.00000000f,  0.70710677f },
    { -0.35355333f, -0.61237252f,  0.70710677f },
    {  0.35355336f, -0.61237246f,  0.70710677f },
    {  1.00000000f,  0.00000000f,  0.00000000f },
    {  0.49999997f,  0.86602545f,  0.00000000f },
    { -0.50000006f,  0.86602539f,  0.00000000f },
    { -1.00000000f,  0.00000000f,  0.00000000f },
    { -0.49999991f, -0.86602545f,  0.00000000f },
    {  0.49999991f, -0.86602545f,  0.00000000f },
};
static vec3_t   s_probe_results[AL_NUM_PROBES];
static float    s_probe_avg;        // average bounding-box dimension (wu)
static vec3_t   s_probe_ext;        // bbox extents (max-min per axis)
static int      s_probe_next_time;  // cl.time threshold for next probe
static int      s_probe_index;      // which probe fires next

// Hysteresis: require dimension to cross threshold±margin before switching.
#define HYST_MARGIN  30.0f

static void AL_StreamStop(void);
static void AL_StopChannel(channel_t *ch);

// Small stable hash of a device id, for a compact `soundinfo` display (endpoint
// ids are long GUID paths; we don't want to dump the whole thing every call).
static unsigned AL_HashDeviceId(const char *s)
{
    unsigned h = 2166136261u;   // FNV-1a offset basis
    for (; s && *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h;
}

static void AL_SoundInfo(void)
{
    ALfloat gain = -1;
    ALint stream_state = 0;
    LPALGETLISTENERF get_listener = (LPALGETLISTENERF)qalGetProcAddress("alGetListenerf");
    if (get_listener)
        get_listener(AL_GAIN, &gain);
    qalGetSourcei(s_stream, AL_SOURCE_STATE, &stream_state);
    Com_Printf("Audio focus: policy=%d window=%d active=%d listener_gain=%.3f stream_state=%#x\n",
               Cvar_VariableInteger("s_auto_focus"), cls.active, s_active,
               (double)gain, stream_state);
    Com_Printf("AL_VENDOR: %s\n", qalGetString(AL_VENDOR));
    Com_Printf("AL_RENDERER: %s\n", qalGetString(AL_RENDERER));
    Com_Printf("AL_VERSION: %s\n", qalGetString(AL_VERSION));
    Com_Printf("AL_EXTENSIONS: %s\n", qalGetString(AL_EXTENSIONS));
    Com_Printf("Number of sources: %d\n", s_numchannels);
    Com_Printf("Music stream underruns: %u\n", s_stream_underruns);
    cvar_t *khz = Cvar_Get("s_khz", "44", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Com_Printf("Requested rate: %d kHz\n", khz->integer);
    int rate = QAL_GetSampleRate();
    Com_Printf("Device rate: %d Hz\n", rate);
    Com_Printf("Float buffers: %s\n", s_supports_float ? "yes" : "no");
    const char *fmt = s_sampleformat ? s_sampleformat->string : "auto";
    Com_Printf("Requested format: %s\n", fmt);
    sampleformat_t sfmt = S_GetSampleFormat();
    bool active_float = s_supports_float && (sfmt == SFMT_FLOAT32 || sfmt == SFMT_AUTO);
    Com_Printf("Active precision: %s\n", active_float ? "float32 upload" : "s16 upload");
    if (sfmt == SFMT_FLOAT32 && !s_supports_float)
        Com_Printf("  (float32 requested but runtime lacks float buffer support — fallback to s16)\n");
    if (al_resampler)
        Com_Printf("Resampler: %s (index %d)\n", al_resampler->string, (int)s_resampler_index);

    // Live OS default-device follow (s_auto_device) diagnostics — printed only
    // here, never per poll.
    {
        bool en = s_auto_device_ref && s_auto_device_ref->integer;
        Com_Printf("Auto-follow default device: %s\n", en ? "enabled" : "disabled");
        Com_Printf("  Riding OS default (al_device empty): %s\n",
                   QAL_UsingDefaultDevice() ? "yes" : "no");
        if (al_default_dev[0]) {
            size_t n = strlen(al_default_dev);
            const char *tail = al_default_dev + (n > 12 ? n - 12 : 0);
            Com_Printf("  Current default endpoint: hash=%08X tail=...%s\n",
                       AL_HashDeviceId(al_default_dev), tail);
        } else {
            Com_Printf("  Current default endpoint: (none captured)\n");
        }
        Com_Printf("  Last endpoint query: %s (status 0x%lX)\n",
                   al_dev_last_query_ok ? "ok" : "failed",
                   (unsigned long)al_dev_last_status);
        Com_Printf("  Pending follow-restart: %s\n", al_dev_restart_pending ? "yes" : "no");
        {
            bool rarmed = false;
            int  rattempts = 0;
            S_GetDeviceFollowRetry(&rarmed, &rattempts);
            Com_Printf("  Dead-audio recovery retry: %s (attempt %d/%d)\n",
                       rarmed ? "armed" : "idle", rattempts, S_DEVICE_FOLLOW_MAX_RETRIES);
        }
        Com_Printf("  Last failure: %s\n", al_dev_last_fail[0] ? al_dev_last_fail : "none");
    }
}

static void s_underwater_gain_hf_changed(cvar_t *self)
{
    if (s_underwater_flag) {
        for (int i = 0; i < s_numchannels; i++)
            qalSourcei(s_srcnums[i], AL_DIRECT_FILTER, 0);
        s_underwater_flag = false;
    }

    qalFilterf(s_underwater_filter, AL_LOWPASS_GAINHF, Cvar_ClampValue(self, 0.001f, 1));
}

static void al_merge_looping_changed(cvar_t *self)
{
    int         i;
    channel_t   *ch;

    for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
        if (ch->autosound)
            AL_StopChannel(ch);
    }
}

static void s_volume_changed(cvar_t *self)
{
    /* Q2PRO-X: runtime gain multiplier + demo-playback multiplier.
     * `s_volume` is always the master; cl_demoplayer_volume only
     * scales it while a demo is playing. */
    float base = Cvar_ClampValue(self, 0, 1);
    if (s_volume_override >= 0.0f)
        base *= Q_clipf(s_volume_override, 0.0f, 1.0f);
    /* Focus applies to every source, including voice and reverb tails. A
     * volume/OLED/demo update while inactive must not unmute the listener. */
    qalListenerf(AL_GAIN, s_active ? base * s_runtime_gain : 0.0f);
}

// Returns true if room acoustics are currently active.
static bool AL_RoomEnabled(void)
{
    return s_eax_slot && al_reverb->integer && cl.bsp;
}

// Apply world slot gain from al_eax_wet (live, no snd_restart needed).
static void AL_ApplyWorldWet(void)
{
    if (!s_eax_slot || !qalAuxiliaryEffectSlotf)
        return;
    float wet = Q_clipf(al_eax_wet->value, 0.0f, 1.0f);
    qalAuxiliaryEffectSlotf(s_eax_slot, AL_EFFECTSLOT_GAIN, wet);
}

// Apply local wet level (live, no snd_restart needed).
// Dual-slot: set AL_EFFECTSLOT_GAIN on s_local_slot.
// Single-slot fallback: set AL_LOWPASS_GAIN on s_local_wet_filter.
static void AL_ApplyLocalWet(void)
{
    float lw = Q_clipf(al_eax_local_wet->value, 0.0f, 1.0f);
    if (s_local_slot && qalAuxiliaryEffectSlotf) {
        qalAuxiliaryEffectSlotf(s_local_slot, AL_EFFECTSLOT_GAIN, lw);
    } else if (s_local_wet_filter && qalFilterf) {
        qalFilterf(s_local_wet_filter, AL_LOWPASS_GAIN, lw);
    }
}

// al_eax <-> al_reverb runtime alias sync.
static bool s_reverb_alias_sync;

static void al_reverb_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_QueueRestart();
    if (s_reverb_alias_sync) return;
    s_reverb_alias_sync = true;
    Cvar_SetInteger(al_eax, self->integer, FROM_CODE);
    s_reverb_alias_sync = false;
}

static void al_eax_changed(cvar_t *self)
{
    AL_QueueRestart();
    if (s_reverb_alias_sync) return;
    s_reverb_alias_sync = true;
    Cvar_SetInteger(al_reverb, self->integer, FROM_CODE);
    s_reverb_alias_sync = false;
}

static void AL_RebuildCurrentPreset(bool reclassify);
static void AL_LoadExplosionPreset(const EFXEAXREVERBPROPERTIES *tuned_room);

static void al_eax_preset_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_RebuildCurrentPreset(true);
}

// Apply explosion slot gain (live).
static void AL_ApplyExplosionWet(void)
{
    if (!s_explosion_slot || !qalAuxiliaryEffectSlotf)
        return;
    float w = Q_clipf(al_eax_explosion_wet->value, 0.0f, 1.0f);
    qalAuxiliaryEffectSlotf(s_explosion_slot, AL_EFFECTSLOT_GAIN, w);
}

static void al_eax_explosion_wet_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_ApplyExplosionWet();
}

// Apply transport slot gain (live).
static void AL_ApplyTransportWet(void)
{
    if (!s_transport_slot || !qalAuxiliaryEffectSlotf)
        return;
    float w = Q_clipf(al_eax_transport_wet->value, 0.0f, 1.0f);
    qalAuxiliaryEffectSlotf(s_transport_slot, AL_EFFECTSLOT_GAIN, w);
}

static void al_eax_transport_wet_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_ApplyTransportWet();
}

// Generic dirty-only callback for managed cvars without other live behavior.
static void al_managed_dirty_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
}

// Generic callback for cvars that need snd_restart (al_profile, al_resampler, s_khz, etc.).
static void al_restart_changed(cvar_t *self)
{
    AL_QueueRestart();
}

static void al_eax_wet_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_ApplyWorldWet();
}

static void al_eax_local_wet_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_ApplyLocalWet();
}

// Returns true if the merged (relative pan/gain) looping path should be used.
// al_profile 1 and al_reverb 1 both force world-positioned loops.
static bool AL_UseMergedLooping(void)
{
    return al_merge_looping->integer >= s_merge_looping_minval
           && al_profile->integer == 0
           && !al_reverb->integer;
}

static void AL_ApplyDistanceModel(void)
{
    if (al_profile->integer >= 1)
        qalDistanceModel(AL_INVERSE_DISTANCE_CLAMPED);
    else
        qalDistanceModel(AL_LINEAR_DISTANCE_CLAMPED);
}

void AL_ReportProbes(int *linear_err, int *offset_err, int *max_gain_err)
{
    *linear_err = *offset_err = *max_gain_err = -1;
    if (s_started != SS_OAL || !qalGetError || !qalDistanceModel)
        return;
    qalGetError();
    qalDistanceModel(AL_LINEAR_DISTANCE_CLAMPED);
    *linear_err = qalGetError();
    AL_ApplyDistanceModel();
    qalGetError();

    ALuint src = 0;
    for (int i = 0; i < s_numchannels; i++) {
        /* Channel i owns s_srcnums[i]; an idle channel's source is idle. */
        if (!s_channels[i].sfx && s_srcnums[i]) {
            src = s_srcnums[i];
            break;
        }
    }
    if (!src)
        return;     // every source busy: the two source probes did not run
    ALfloat offset = 0, max_gain = 1.0f;
    qalGetSourcef(src, AL_SAMPLE_OFFSET, &offset);
    *offset_err = qalGetError();
    qalGetSourcef(src, AL_MAX_GAIN, &max_gain);
    qalGetError();
    qalSourcef(src, AL_MAX_GAIN, 2.0f);
    *max_gain_err = qalGetError();
    qalSourcef(src, AL_MAX_GAIN, max_gain);
    qalGetError();
}

// -----------------------------------------------------------------------
// Room acoustics (al_reverb / al_eax 1)
// -----------------------------------------------------------------------

// Write preset parameters to effect object and commit to slot.
static void AL_LoadRoomPreset(const EFXEAXREVERBPROPERTIES *r)
{
    qalGetError();
    if (s_eax_eaxreverb) {
        qalEffectf(s_eax_effect,  AL_EAXREVERB_DENSITY,              r->flDensity);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_DIFFUSION,            r->flDiffusion);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_GAIN,                 r->flGain);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_GAINHF,               r->flGainHF);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_GAINLF,               r->flGainLF);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_DECAY_TIME,           r->flDecayTime);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_DECAY_HFRATIO,        r->flDecayHFRatio);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_DECAY_LFRATIO,        r->flDecayLFRatio);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_REFLECTIONS_GAIN,     r->flReflectionsGain);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_REFLECTIONS_DELAY,    r->flReflectionsDelay);
        qalEffectfv(s_eax_effect, AL_EAXREVERB_REFLECTIONS_PAN,      r->flReflectionsPan);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_LATE_REVERB_GAIN,     r->flLateReverbGain);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_LATE_REVERB_DELAY,    r->flLateReverbDelay);
        qalEffectfv(s_eax_effect, AL_EAXREVERB_LATE_REVERB_PAN,      r->flLateReverbPan);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_ECHO_TIME,            r->flEchoTime);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_ECHO_DEPTH,           r->flEchoDepth);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_MODULATION_TIME,      r->flModulationTime);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_MODULATION_DEPTH,     r->flModulationDepth);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_AIR_ABSORPTION_GAINHF,r->flAirAbsorptionGainHF);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_HFREFERENCE,          r->flHFReference);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_LFREFERENCE,          r->flLFReference);
        qalEffectf(s_eax_effect,  AL_EAXREVERB_ROOM_ROLLOFF_FACTOR,  r->flRoomRolloffFactor);
        qalEffecti(s_eax_effect,  AL_EAXREVERB_DECAY_HFLIMIT,        r->iDecayHFLimit);
    } else {
        // Basic AL_EFFECT_REVERB subset
        qalEffectf(s_eax_effect, AL_REVERB_DENSITY,             r->flDensity);
        qalEffectf(s_eax_effect, AL_REVERB_DIFFUSION,           r->flDiffusion);
        qalEffectf(s_eax_effect, AL_REVERB_GAIN,                r->flGain);
        qalEffectf(s_eax_effect, AL_REVERB_GAINHF,              r->flGainHF);
        qalEffectf(s_eax_effect, AL_REVERB_DECAY_TIME,          r->flDecayTime);
        qalEffectf(s_eax_effect, AL_REVERB_DECAY_HFRATIO,       r->flDecayHFRatio);
        qalEffectf(s_eax_effect, AL_REVERB_REFLECTIONS_GAIN,    r->flReflectionsGain);
        qalEffectf(s_eax_effect, AL_REVERB_REFLECTIONS_DELAY,   r->flReflectionsDelay);
        qalEffectf(s_eax_effect, AL_REVERB_LATE_REVERB_GAIN,    r->flLateReverbGain);
        qalEffectf(s_eax_effect, AL_REVERB_LATE_REVERB_DELAY,   r->flLateReverbDelay);
        qalEffecti(s_eax_effect, AL_REVERB_DECAY_HFLIMIT,       r->iDecayHFLimit);
    }
    qalAuxiliaryEffectSloti(s_eax_slot, AL_EFFECTSLOT_EFFECT, (ALint)s_eax_effect);
    if (s_local_slot)
        qalAuxiliaryEffectSloti(s_local_slot, AL_EFFECTSLOT_EFFECT, (ALint)s_eax_effect);
    if (s_explosion_slot && !s_explosion_effect)
        qalAuxiliaryEffectSloti(s_explosion_slot, AL_EFFECTSLOT_EFFECT, (ALint)s_eax_effect);
    if (s_transport_slot)
        qalAuxiliaryEffectSloti(s_transport_slot, AL_EFFECTSLOT_EFFECT, (ALint)s_eax_effect);
}

// Cubic-ease lerp fraction for smooth preset transitions.
static float AL_RoomLerpFrac(void)
{
    if (!s_room_lerp_end || cl.time >= s_room_lerp_end)
        return 1.0f;
    float t = (float)(cl.time - s_room_lerp_start) /
              (float)(s_room_lerp_end - s_room_lerp_start);
    t = Q_clipf(t, 0.0f, 1.0f);
    float b = 1.0f - t;
    return Q_clipf(1.0f - b * b * b, 0.0f, 1.0f);
}

#define ROOM_LERP(field) \
    result.field = s_room_lerp_from.field + \
                   (s_room_lerp_to.field - s_room_lerp_from.field) * f

// Advance the lerp and push new params to the effect object.
static void AL_UpdateRoomLerp(void)
{
    if (!s_room_lerp_end)
        return;

    if (cl.time >= s_room_lerp_end) {
        s_room_active  = s_room_lerp_to;
        s_room_lerp_end = 0;
        AL_LoadRoomPreset(&s_room_active);
        AL_LoadExplosionPreset(&s_room_active);
        return;
    }

    float f = AL_RoomLerpFrac();
    EFXEAXREVERBPROPERTIES result = s_room_lerp_from;
    ROOM_LERP(flDensity);
    ROOM_LERP(flDiffusion);
    ROOM_LERP(flGain);
    ROOM_LERP(flGainHF);
    ROOM_LERP(flGainLF);
    ROOM_LERP(flDecayTime);
    ROOM_LERP(flDecayHFRatio);
    ROOM_LERP(flDecayLFRatio);
    ROOM_LERP(flReflectionsGain);
    ROOM_LERP(flReflectionsDelay);
    ROOM_LERP(flReflectionsPan[0]);
    ROOM_LERP(flReflectionsPan[1]);
    ROOM_LERP(flReflectionsPan[2]);
    ROOM_LERP(flLateReverbGain);
    ROOM_LERP(flLateReverbDelay);
    ROOM_LERP(flLateReverbPan[0]);
    ROOM_LERP(flLateReverbPan[1]);
    ROOM_LERP(flLateReverbPan[2]);
    ROOM_LERP(flEchoTime);
    ROOM_LERP(flEchoDepth);
    ROOM_LERP(flModulationTime);
    ROOM_LERP(flModulationDepth);
    ROOM_LERP(flAirAbsorptionGainHF);
    ROOM_LERP(flHFReference);
    ROOM_LERP(flLFReference);
    ROOM_LERP(flRoomRolloffFactor);
    result.iDecayHFLimit = s_room_lerp_to.iDecayHFLimit;
    AL_LoadRoomPreset(&result);
    AL_LoadExplosionPreset(&result);
}

// Fire one BSP probe ray per call (throttled to one every 13 ms).
// Maintains s_probe_avg: average bounding-box dimension of all probe endpoints.
static void AL_ProbeEnvironment(void)
{
    if (!cl.bsp)
        return;
    if (cl.time < s_probe_next_time)
        return;

    s_probe_next_time = cl.time + 13;

    vec3_t end;
    VectorMA(listener_origin, 8192.0f, s_reverb_probes[s_probe_index], end);

    trace_t tr;
    CL_Trace(&tr, listener_origin, end, vec3_origin, vec3_origin, MASK_SOLID);
    VectorSubtract(tr.endpos, listener_origin, s_probe_results[s_probe_index]);

    // Sky = open upward — extend that probe to avoid clamping to a low ceiling.
    if (s_probe_index < 2 && tr.surface && (tr.surface->flags & SURF_SKY))
        s_probe_results[s_probe_index][2] += 4096.0f;

    s_probe_index = (s_probe_index + 1) % AL_NUM_PROBES;

    // Rebuild bounding box from all probe results and derive average extent.
    vec3_t mins = { 99999.0f, 99999.0f, 99999.0f };
    vec3_t maxs = { -99999.0f, -99999.0f, -99999.0f };
    for (int i = 0; i < AL_NUM_PROBES; i++) {
        for (int j = 0; j < 3; j++) {
            if (s_probe_results[i][j] < mins[j]) mins[j] = s_probe_results[i][j];
            if (s_probe_results[i][j] > maxs[j]) maxs[j] = s_probe_results[i][j];
        }
    }
    VectorSubtract(maxs, mins, s_probe_ext);
    s_probe_avg = (s_probe_ext[0] + s_probe_ext[1] + s_probe_ext[2]) / 3.0f;
}

// Hysteresis helper: threshold with ±margin to reduce twitching.
static bool AL_AboveThreshold(float val, float thresh, room_class_t current, room_class_t above_class)
{
    return val > (current == above_class ? thresh - HYST_MARGIN : thresh + HYST_MARGIN);
}

// Trace downward for floor detection. Returns true if floor exists within 256 wu.
// Optionally fills *out_ti with the texinfo pointer.
static bool AL_TraceFloor(const mtexinfo_t **out_ti)
{
    if (out_ti) *out_ti = NULL;
    if (!cl.bsp)
        return false;
    vec3_t down;
    VectorCopy(listener_origin, down);
    down[2] -= 256.0f;
    trace_t tr;
    CL_Trace(&tr, listener_origin, down, vec3_origin, vec3_origin, MASK_SOLID);
    if (tr.fraction >= 1.0f || !tr.surface)
        return false;
    if (out_ti)
        *out_ti = (const mtexinfo_t *)tr.surface;
    return true;
}

// Cached floor acoustic material (updated per-frame in AL_UpdateReverb).
static amat_t       s_floor_amat;
static const char  *s_floor_texname;  // for debug only
static const char  *s_floor_matname;  // for debug only

// Classify the listener's current environment into a room class.
static room_class_t AL_ClassifyRoom(void)
{
    // No BSP loaded yet (startup or between maps) — stay generic.
    if (!cl.bsp) {
        s_floor_amat = AMAT_UNKNOWN; s_floor_texname = NULL; s_floor_matname = NULL;
        return ROOM_GENERIC;
    }

    // Underwater always overrides.
    if (S_IsUnderWater()) {
        s_floor_amat = AMAT_UNKNOWN; s_floor_texname = NULL; s_floor_matname = NULL;
        return ROOM_UNDERWATER;
    }

    // Manual preset override (al_eax_preset 0-6).
    if (al_eax_preset->integer >= 0 && al_eax_preset->integer < ROOM_COUNT) {
        s_floor_amat = AMAT_UNKNOWN; s_floor_texname = NULL; s_floor_matname = NULL;
        return (room_class_t)al_eax_preset->integer;
    }

    // Floor check: no floor within 256 wu OR huge probe average → outdoor.
    const mtexinfo_t *floor_ti = NULL;
    if (!AL_TraceFloor(&floor_ti) || s_probe_avg > 2000.0f) {
        s_floor_amat = AMAT_UNKNOWN; s_floor_texname = NULL; s_floor_matname = NULL;
        return ROOM_OUTDOOR;
    }

    // Update cached floor material for debug + sub-preset selection.
    if (floor_ti) {
        s_floor_amat    = AL_GetAcousticMaterial(floor_ti);
        s_floor_texname = floor_ti->name;
        s_floor_matname = floor_ti->material[0] ? floor_ti->material : NULL;
    } else {
        s_floor_amat    = AMAT_UNKNOWN;
        s_floor_texname = NULL;
        s_floor_matname = NULL;
    }

    // Corridor detection: bbox-based horizontal anisotropy (orientation-independent).
    float h_max = max(s_probe_ext[0], s_probe_ext[1]);
    float h_min = min(s_probe_ext[0], s_probe_ext[1]);
    float aniso = h_min / (h_max + 0.1f);
    if (aniso < 0.4f && s_probe_avg < 600.0f)
        return ROOM_CORRIDOR;

    // Dimension buckets with hysteresis.
    if (AL_AboveThreshold(s_probe_avg, 1500.0f, s_room_current, ROOM_OUTDOOR))
        return ROOM_OUTDOOR;
    if (AL_AboveThreshold(s_probe_avg, 600.0f, s_room_current, ROOM_LARGE_HALL))
        return ROOM_LARGE_HALL;
    if (AL_AboveThreshold(s_probe_avg, 200.0f, s_room_current, ROOM_MEDIUM))
        return ROOM_MEDIUM;
    return ROOM_SMALL;
}

// Select internal preset for a room class.
// Uses probe data + acoustic material to pick richer sub-presets when auto-classifying.
static const EFXEAXREVERBPROPERTIES *AL_SelectBasePreset(room_class_t rc)
{
    // For manually forced classes, use the default mapping.
    if (al_eax_preset->integer >= 0)
        return &s_ipresets[s_room_default_preset[rc]];

    // Auto mode: pick richer sub-presets based on probe dimensions + acoustic material.
    amat_t mat = s_floor_amat;

    switch (rc) {
    case ROOM_LARGE_HALL:
        if (mat == AMAT_METAL)      return &s_ipresets[IPRESET_HANGAR];
        if (s_probe_avg > 1200.0f)  return &s_ipresets[IPRESET_HANGAR];
        if (s_probe_avg > 800.0f)   return &s_ipresets[IPRESET_AUDITORIUM];
        return &s_ipresets[IPRESET_CONCERTHALL];
    case ROOM_CORRIDOR:
        if (mat == AMAT_SEWER)      return &s_ipresets[IPRESET_SEWERPIPE];
        if (mat == AMAT_METAL)      return &s_ipresets[IPRESET_SEWERPIPE];
        if (s_probe_avg < 200.0f)   return &s_ipresets[IPRESET_HALLWAY];
        return &s_ipresets[IPRESET_STONECORRIDOR];
    case ROOM_MEDIUM:
        if (mat == AMAT_SEWER)      return &s_ipresets[IPRESET_SEWERPIPE];
        if (s_probe_avg > 450.0f)   return &s_ipresets[IPRESET_CAVE];
        return &s_ipresets[IPRESET_STONEROOM];
    case ROOM_OUTDOOR:
        if (s_probe_avg > 3000.0f)  return &s_ipresets[IPRESET_MOUNTAINS];
        if (s_probe_avg > 1500.0f)  return &s_ipresets[IPRESET_PLAIN];
        return &s_ipresets[IPRESET_CITY];
    default:
        return &s_ipresets[s_room_default_preset[rc]];
    }
}

// Apply user tuning multipliers to a base preset. Does not modify the input.
static EFXEAXREVERBPROPERTIES AL_ApplyUserTuning(const EFXEAXREVERBPROPERTIES *base)
{
    EFXEAXREVERBPROPERTIES out = *base;

    float refl  = Q_clipf(al_reverb_reflections->value, 0.0f, 4.0f);
    float late  = Q_clipf(al_reverb_late->value,        0.0f, 4.0f);
    float decay = Q_clipf(al_reverb_decay->value,       0.1f, 50.0f);
    float delay = Q_clipf(al_reverb_delay->value,       0.1f, 4.0f);
    float hf    = Q_clipf(al_reverb_hf->value,          0.0f, 4.0f);
    float diff  = Q_clipf(al_reverb_diffusion->value,   0.0f, 2.0f);

    out.flReflectionsGain  = Q_clipf(out.flReflectionsGain * refl,  0.0f, 3.16f);
    out.flLateReverbGain   = Q_clipf(out.flLateReverbGain * late,   0.0f, 10.0f);
    out.flDecayTime        = Q_clipf(out.flDecayTime * decay,       0.1f, 20.0f);
    out.flReflectionsDelay = Q_clipf(out.flReflectionsDelay * delay, 0.0f, 0.3f);
    out.flLateReverbDelay  = Q_clipf(out.flLateReverbDelay * delay,  0.0f, 0.1f);
    out.flGainHF           = Q_clipf(out.flGainHF * hf,             0.0f, 1.0f);
    out.flDiffusion        = Q_clipf(out.flDiffusion * diff,        0.0f, 1.0f);

    return out;
}

// Build explosion-shaped preset from the current active room preset.
// Applies explosion-specific decay and late multipliers on top.
static EFXEAXREVERBPROPERTIES AL_ApplyExplosionTailTuning(const EFXEAXREVERBPROPERTIES *base)
{
    EFXEAXREVERBPROPERTIES out = *base;
    float decay = Q_clipf(al_eax_explosion_decay->value, 1.0f, 3.0f);
    float late  = Q_clipf(al_eax_explosion_late->value,  1.0f, 2.0f);
    out.flDecayTime      = Q_clipf(out.flDecayTime * decay, 0.1f, 20.0f);
    out.flLateReverbGain = Q_clipf(out.flLateReverbGain * late, 0.0f, 10.0f);
    return out;
}

// Write explosion preset to explosion effect object and commit to explosion slot.
static void AL_LoadExplosionPreset(const EFXEAXREVERBPROPERTIES *tuned_room)
{
    if (!s_explosion_effect || !s_explosion_slot)
        return;
    EFXEAXREVERBPROPERTIES expl = AL_ApplyExplosionTailTuning(tuned_room);
    // Write params to explosion effect (same format as AL_LoadRoomPreset).
    qalGetError();
    if (s_eax_eaxreverb) {
        qalEffectf(s_explosion_effect, AL_EAXREVERB_DENSITY,              expl.flDensity);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_DIFFUSION,            expl.flDiffusion);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_GAIN,                 expl.flGain);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_GAINHF,               expl.flGainHF);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_GAINLF,               expl.flGainLF);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_DECAY_TIME,           expl.flDecayTime);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_DECAY_HFRATIO,        expl.flDecayHFRatio);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_DECAY_LFRATIO,        expl.flDecayLFRatio);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_REFLECTIONS_GAIN,     expl.flReflectionsGain);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_REFLECTIONS_DELAY,    expl.flReflectionsDelay);
        qalEffectfv(s_explosion_effect,AL_EAXREVERB_REFLECTIONS_PAN,      expl.flReflectionsPan);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_LATE_REVERB_GAIN,     expl.flLateReverbGain);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_LATE_REVERB_DELAY,    expl.flLateReverbDelay);
        qalEffectfv(s_explosion_effect,AL_EAXREVERB_LATE_REVERB_PAN,      expl.flLateReverbPan);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_ECHO_TIME,            expl.flEchoTime);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_ECHO_DEPTH,           expl.flEchoDepth);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_MODULATION_TIME,      expl.flModulationTime);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_MODULATION_DEPTH,     expl.flModulationDepth);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_AIR_ABSORPTION_GAINHF,expl.flAirAbsorptionGainHF);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_HFREFERENCE,          expl.flHFReference);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_LFREFERENCE,          expl.flLFReference);
        qalEffectf(s_explosion_effect, AL_EAXREVERB_ROOM_ROLLOFF_FACTOR,  expl.flRoomRolloffFactor);
        qalEffecti(s_explosion_effect, AL_EAXREVERB_DECAY_HFLIMIT,        expl.iDecayHFLimit);
    } else {
        qalEffectf(s_explosion_effect, AL_REVERB_DENSITY,             expl.flDensity);
        qalEffectf(s_explosion_effect, AL_REVERB_DIFFUSION,           expl.flDiffusion);
        qalEffectf(s_explosion_effect, AL_REVERB_GAIN,                expl.flGain);
        qalEffectf(s_explosion_effect, AL_REVERB_GAINHF,              expl.flGainHF);
        qalEffectf(s_explosion_effect, AL_REVERB_DECAY_TIME,          expl.flDecayTime);
        qalEffectf(s_explosion_effect, AL_REVERB_DECAY_HFRATIO,       expl.flDecayHFRatio);
        qalEffectf(s_explosion_effect, AL_REVERB_REFLECTIONS_GAIN,    expl.flReflectionsGain);
        qalEffectf(s_explosion_effect, AL_REVERB_REFLECTIONS_DELAY,   expl.flReflectionsDelay);
        qalEffectf(s_explosion_effect, AL_REVERB_LATE_REVERB_GAIN,    expl.flLateReverbGain);
        qalEffectf(s_explosion_effect, AL_REVERB_LATE_REVERB_DELAY,   expl.flLateReverbDelay);
        qalEffecti(s_explosion_effect, AL_REVERB_DECAY_HFLIMIT,       expl.iDecayHFLimit);
    }
    qalAuxiliaryEffectSloti(s_explosion_slot, AL_EFFECTSLOT_EFFECT, (ALint)s_explosion_effect);
}

// Called every frame when al_reverb is active.
static void AL_UpdateReverb(void)
{
    if (!s_eax_slot)
        return;

    AL_ProbeEnvironment();

    room_class_t new_class = AL_ClassifyRoom();
    if (new_class != s_room_current) {
        const EFXEAXREVERBPROPERTIES *base = AL_SelectBasePreset(new_class);
        EFXEAXREVERBPROPERTIES tuned = AL_ApplyUserTuning(base);

        s_room_lerp_from  = s_room_active;
        s_room_lerp_to    = tuned;
        s_room_lerp_start = cl.time;
        int lerp_ms = (int)(al_reverb_lerp_time->value * 1000.0f);
        s_room_lerp_end   = cl.time + max(lerp_ms, 1);
        s_room_current    = new_class;

        if (al_eax_debug->integer) {
            float h_max = max(s_probe_ext[0], s_probe_ext[1]);
            float h_min = min(s_probe_ext[0], s_probe_ext[1]);
            Com_Printf("al_reverb: preset=%s dim=%.0f aniso=%.2f\n",
                       s_room_names[new_class], s_probe_avg,
                       h_min / (h_max + 0.1f));
        }
    }

    AL_UpdateRoomLerp();
}

static void AL_ReverbInfo_f(void)
{
    if (!al_reverb) {
        Com_Printf("OpenAL not initialized.\n");
        return;
    }
    Com_Printf("=== al_reverb info ===\n");
    Com_Printf("  al_reverb    : %d\n", al_reverb->integer);
    Com_Printf("  al_eax       : %d  (alias)\n", al_eax->integer);
    Com_Printf("  slot active  : %s\n", s_eax_slot ? "yes" : "no");
    Com_Printf("  effect type  : %s\n", s_eax_eaxreverb ? "AL_EFFECT_EAXREVERB" : "AL_EFFECT_REVERB");

    if (s_eax_slot) {
        Com_Printf("  room class   : %s  (%d)\n", s_room_names[s_room_current], (int)s_room_current);
        Com_Printf("  probe_avg    : %.1f wu\n", s_probe_avg);
        Com_Printf("  bbox extents : %.0f x %.0f x %.0f\n", s_probe_ext[0], s_probe_ext[1], s_probe_ext[2]);
        float h_max = max(s_probe_ext[0], s_probe_ext[1]);
        float h_min = min(s_probe_ext[0], s_probe_ext[1]);
        float aniso = h_min / (h_max + 0.1f);
        Com_Printf("  h_anisotropy : %.2f  (< 0.4 + dim < 600 → corridor)\n", aniso);
        Com_Printf("  floor_tex    : %s\n", s_floor_texname ? s_floor_texname : "(none)");
        Com_Printf("  floor_mat    : %s\n", s_floor_matname ? s_floor_matname : "(none)");
        Com_Printf("  acoustic_mat : %s\n", s_amat_names[s_floor_amat]);
        Com_Printf("  lerp active  : %s", s_room_lerp_end ? "yes" : "no");
        if (s_room_lerp_end)
            Com_Printf("  (%d ms remaining)\n", s_room_lerp_end - cl.time);
        else
            Com_Printf("\n");
    }

    Com_Printf("  al_eax_preset: %d  (%s)\n",
               al_eax_preset->integer,
               al_eax_preset->integer < 0 ? "auto" : "forced");
    Com_Printf("  al_eax_wet   : %.3f  (world slot gain)\n",    al_eax_wet->value);
    Com_Printf("  al_eax_local : %.3f  (local filter gain)\n",  al_eax_local_wet->value);
    Com_Printf("  al_eax_occl  : %d\n",   al_eax_occlusion->integer);
    Com_Printf("  al_eax_debug : %d\n",   al_eax_debug->integer);
    Com_Printf("  lerp_time    : %.2f s\n", al_reverb_lerp_time->value);
    Com_Printf("  routing      : %s\n",
               s_transport_slot ? "quad-slot (world + local + explosion + transport)" :
               s_explosion_slot ? "triple-slot (world + local + explosion)" :
               s_local_slot ? "dual-slot (world + local)" : "single-slot + filter");
    if (s_transport_slot)
        Com_Printf("  transport_wet: %.3f\n", al_eax_transport_wet->value);
    if (s_explosion_slot) {
        Com_Printf("  explosion_wet: %.3f\n", al_eax_explosion_wet->value);
        Com_Printf("  explosion_fx : %s\n", s_explosion_effect ? "derived" : "fallback(shared)");
        if (s_explosion_effect) {
            Com_Printf("  explo_decay  : %.2f\n", al_eax_explosion_decay->value);
            Com_Printf("  explo_late   : %.2f\n", al_eax_explosion_late->value);
        }
    }
    Com_Printf("  local_filter : %s\n",  s_local_wet_filter ? "yes" : (s_local_slot ? "n/a (dual-slot)" : "no"));
    Com_Printf("  occl_filter  : %s\n",  s_occlusion_filter ? "yes" : "no");
    Com_Printf("  max_sends    : %d\n",  qal_max_sends);
}

// Central helper: reclassify (optional), rebuild tuned preset, snap immediately.
static void AL_RebuildCurrentPreset(bool reclassify)
{
    if (!s_eax_slot)
        return;
    if (reclassify) {
        AL_ProbeEnvironment();
        s_room_current = AL_ClassifyRoom();
    }
    const EFXEAXREVERBPROPERTIES *base = AL_SelectBasePreset(s_room_current);
    s_room_active  = AL_ApplyUserTuning(base);
    s_room_lerp_end = 0;
    AL_LoadRoomPreset(&s_room_active);
    AL_LoadExplosionPreset(&s_room_active);
    AL_ApplyWorldWet();
    AL_ApplyLocalWet();
    AL_ApplyExplosionWet();
    AL_ApplyTransportWet();
}

// Changed callback for explosion tail cvars.
static void al_eax_explosion_tuning_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_LoadExplosionPreset(&s_room_active);
}

// Changed callback shared by all 6 shaping cvars.
static void al_reverb_shaping_changed(cvar_t *self)
{
    AL_MarkProfileDirty();
    AL_RebuildCurrentPreset(false);
}

static void AL_ReverbReload_f(void)
{
    if (!s_eax_slot) {
        Com_Printf("al_reverb: not active.\n");
        return;
    }
    AL_RebuildCurrentPreset(true);
    Com_Printf("al_reverb: reloaded preset '%s'.\n", s_room_names[s_room_current]);
}

bool AL_MenuUnderwaterAvailable(void)
{
    return s_underwater_filter != 0;
}

bool AL_MenuReverbAvailable(const char *name)
{
    if (!qal_efx_reverb)
        return false;
    // Keep the master available even if allocation failed, so it can be retried.
    if (!strcmp(name, "al_reverb") || !strcmp(name, "al_eax_enable"))
        return true;
    const bool active = al_reverb && al_reverb->integer;
    if (active && !s_eax_slot)
        return false;
    if (!strcmp(name, "al_eax_occlusion"))
        return active ? s_occlusion_filter != 0 : qalGenFilters != NULL;
    if (!strcmp(name, "al_eax_local_wet"))
        return active ? s_local_slot || s_local_wet_filter : qal_max_sends >= 2 || qalGenFilters;
    if (!strcmp(name, "al_eax_explosion_wet"))
        return active ? s_explosion_slot != 0 : qal_max_sends >= 3;
    if (!strcmp(name, "al_eax_explosion_decay") || !strcmp(name, "al_eax_explosion_late"))
        return active ? s_explosion_effect != 0 : qal_max_sends >= 3;
    if (!strcmp(name, "al_eax_transport_wet"))
        return active ? s_transport_slot != 0 : qal_max_sends >= 4;
    if (!strcmp(name, "al_reverb_reload"))
        return s_eax_slot != 0;
    return true;
}

static bool AL_InitReverb(void)
{
    if (!qal_efx_reverb)
        return false;

    qalGetError();

    // Effect object
    qalGenEffects(1, &s_eax_effect);
    if (qalGetError()) {
        Com_WPrintf("al_reverb: failed to generate effect object, disabling.\n");
        s_eax_effect = 0;
        return false;
    }

    // Prefer EAXREVERB, fall back to basic REVERB.
    qalEffecti(s_eax_effect, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
    if (qalGetError()) {
        qalEffecti(s_eax_effect, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
        if (qalGetError()) {
            Com_WPrintf("al_reverb: reverb effect type not supported, disabling.\n");
            qalDeleteEffects(1, &s_eax_effect);
            s_eax_effect = 0;
            return false;
        }
        s_eax_eaxreverb = false;
        Com_DPrintf("al_reverb: using AL_EFFECT_REVERB (basic)\n");
    } else {
        s_eax_eaxreverb = true;
        Com_DPrintf("al_reverb: using AL_EFFECT_EAXREVERB\n");
    }

    // World reverb slot.
    qalGenAuxiliaryEffectSlots(1, &s_eax_slot);
    if (qalGetError()) {
        Com_WPrintf("al_reverb: failed to generate aux slot, disabling.\n");
        qalDeleteEffects(1, &s_eax_effect);
        s_eax_effect = 0;
        s_eax_slot = 0;
        return false;
    }

    // Dual-slot mode: if runtime supports 2+ sends, create a dedicated local slot.
    if (qal_max_sends >= 2) {
        qalGenAuxiliaryEffectSlots(1, &s_local_slot);
        if (qalGetError()) {
            s_local_slot = 0;
            Com_DPrintf("al_reverb: could not create local slot, using filter fallback.\n");
        }
    }

    // Triple-slot mode: if runtime supports 3+ sends, create explosion slot.
    if (qal_max_sends >= 3 && s_local_slot) {
        qalGenAuxiliaryEffectSlots(1, &s_explosion_slot);
        if (qalGetError()) {
            s_explosion_slot = 0;
            Com_DPrintf("al_reverb: could not create explosion slot.\n");
        }
    }

    // Quad-slot mode: if runtime supports 4+ sends, create transport slot.
    if (qal_max_sends >= 4 && s_explosion_slot) {
        qalGenAuxiliaryEffectSlots(1, &s_transport_slot);
        if (qalGetError()) {
            s_transport_slot = 0;
            Com_DPrintf("al_reverb: could not create transport slot.\n");
        }
    }

    // Create derived explosion effect for the explosion slot (Phase 6B).
    if (s_explosion_slot) {
        qalGenEffects(1, &s_explosion_effect);
        if (qalGetError()) {
            s_explosion_effect = 0;
            Com_DPrintf("al_reverb: could not create explosion effect, using shared.\n");
        } else {
            qalEffecti(s_explosion_effect, AL_EFFECT_TYPE,
                       s_eax_eaxreverb ? AL_EFFECT_EAXREVERB : AL_EFFECT_REVERB);
            if (qalGetError()) {
                qalDeleteEffects(1, &s_explosion_effect);
                s_explosion_effect = 0;
                Com_DPrintf("al_reverb: explosion effect type not supported, using shared.\n");
            }
        }
    }

    if (s_transport_slot)
        Com_DPrintf("al_reverb: quad-slot mode (world + local + explosion + transport).\n");
    else if (s_explosion_slot)
        Com_DPrintf("al_reverb: triple-slot mode (world + local + explosion%s).\n",
                    s_explosion_effect ? ", derived fx" : ", shared fx");
    else if (s_local_slot)
        Com_DPrintf("al_reverb: dual-slot mode (world + local).\n");

    // Create filters: occlusion always needed; local-wet filter only for single-slot fallback.
    if (qalGenFilters) {
        if (!s_local_slot) {
            // Single-slot fallback: lowpass filter attenuates local send level.
            qalGenFilters(1, &s_local_wet_filter);
            qalFilteri(s_local_wet_filter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
            qalFilterf(s_local_wet_filter, AL_LOWPASS_GAINHF, 1.0f);
            AL_ApplyLocalWet();
        }

        qalGenFilters(1, &s_occlusion_filter);
        qalFilteri(s_occlusion_filter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        // Gain/GainHF are set dynamically per-source in AL_PlayChannel (graded occlusion).

        if (qalGetError()) {
            if (s_local_wet_filter)  { qalDeleteFilters(1, &s_local_wet_filter);  s_local_wet_filter  = 0; }
            if (s_occlusion_filter)  { qalDeleteFilters(1, &s_occlusion_filter);  s_occlusion_filter  = 0; }
            Com_WPrintf("al_reverb: could not create send filters.\n");
        }
    }

    // All game sources start with no aux send.
    for (int i = 0; i < s_numchannels; i++)
        qalSource3i(s_srcnums[i], AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);

    // Load initial preset (generic) immediately.
    s_room_current    = ROOM_GENERIC;
    s_room_active     = AL_ApplyUserTuning(&s_ipresets[IPRESET_GENERIC]);
    s_room_lerp_end   = 0;
    s_probe_avg       = 0.0f;
    s_probe_index     = 0;
    s_probe_next_time = 0;
    memset(s_probe_results, 0, sizeof(s_probe_results));
    AL_LoadRoomPreset(&s_room_active);
    AL_LoadExplosionPreset(&s_room_active);
    // Apply slot gains (must be after slots are created).
    AL_ApplyWorldWet();
    AL_ApplyLocalWet();
    AL_ApplyExplosionWet();
    AL_ApplyTransportWet();

    Com_Printf("Room acoustics (EFX reverb) initialized.\n");
    return true;
}

static void AL_ShutdownReverb(void)
{
    if (s_eax_slot || s_local_slot) {
        for (int i = 0; i < s_numchannels; i++) {
            qalSourcei(s_srcnums[i], AL_DIRECT_FILTER, AL_FILTER_NULL);
            qalSource3i(s_srcnums[i], AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
        }
    }
    if (s_explosion_effect) {
        qalDeleteEffects(1, &s_explosion_effect);
        s_explosion_effect = 0;
    }
    if (s_transport_slot) {
        qalDeleteAuxiliaryEffectSlots(1, &s_transport_slot);
        s_transport_slot = 0;
    }
    if (s_explosion_slot) {
        qalDeleteAuxiliaryEffectSlots(1, &s_explosion_slot);
        s_explosion_slot = 0;
    }
    if (s_local_slot) {
        qalDeleteAuxiliaryEffectSlots(1, &s_local_slot);
        s_local_slot = 0;
    }
    if (s_eax_slot) {
        qalDeleteAuxiliaryEffectSlots(1, &s_eax_slot);
        s_eax_slot = 0;
    }
    if (s_eax_effect) {
        qalDeleteEffects(1, &s_eax_effect);
        s_eax_effect = 0;
    }
    if (s_local_wet_filter) {
        qalDeleteFilters(1, &s_local_wet_filter);
        s_local_wet_filter = 0;
    }
    if (s_occlusion_filter) {
        qalDeleteFilters(1, &s_occlusion_filter);
        s_occlusion_filter = 0;
    }
    s_eax_eaxreverb = false;
    s_room_lerp_end  = 0;
}

// Short alias → runtime name mapping for convenience.
static const struct { const char *alias; const char *runtime; } s_resampler_aliases[] = {
    { "point",        "Nearest" },
    { "nearest",      "Nearest" },
    { "linear",       "Linear" },
    { "cubic",        "Cubic" },
    { "bsinc12",      "11th order Sinc" },
    { "fast_bsinc12", "11th order Sinc (fast)" },
    { "bsinc24",      "23rd order Sinc" },
    { "fast_bsinc24", "23rd order Sinc (fast)" },
};

// Resolve al_resampler string name to runtime index. Returns -1 if not found.
static ALint AL_FindResamplerIndex(const char *name)
{
    if (!qal_source_resampler || !qalGetStringiSOFT)
        return -1;
    if (!name || !name[0] || !Q_stricmp(name, "default"))
        return qal_default_resampler;

    // Try alias expansion first.
    const char *lookup = name;
    for (int a = 0; a < q_countof(s_resampler_aliases); a++) {
        if (!Q_stricmp(name, s_resampler_aliases[a].alias)) {
            lookup = s_resampler_aliases[a].runtime;
            break;
        }
    }

    // Match against runtime names (case-insensitive).
    for (int i = 0; i < qal_num_resamplers; i++) {
        const char *rname = qalGetStringiSOFT(AL_RESAMPLER_NAME_SOFT, i);
        if (rname && !Q_stricmp(rname, lookup))
            return i;
    }
    return -1;
}

// Apply s_resampler_index to a source if extension is available.
static void AL_ApplyResampler(ALuint src)
{
    if (s_resampler_index >= 0 && qal_source_resampler)
        qalSourcei(src, AL_SOURCE_RESAMPLER_SOFT, s_resampler_index);
}

static void AL_ResamplerList_f(void)
{
    if (!qal_source_resampler) {
        Com_Printf("AL_SOFT_source_resampler: not available.\n");
        return;
    }
    Com_Printf("AL_SOFT_source_resampler: %d resamplers\n", qal_num_resamplers);
    Com_Printf("  default: %d\n", qal_default_resampler);
    const char *resolved = (s_resampler_index >= 0 && s_resampler_index < qal_num_resamplers)
        ? qalGetStringiSOFT(AL_RESAMPLER_NAME_SOFT, s_resampler_index) : "?";
    Com_Printf("  requested: \"%s\"\n", al_resampler ? al_resampler->string : "default");
    Com_Printf("  resolved : \"%s\" (index %d)\n", resolved, (int)s_resampler_index);
    for (int i = 0; i < qal_num_resamplers; i++) {
        const char *name = qalGetStringiSOFT(AL_RESAMPLER_NAME_SOFT, i);
        Com_Printf("  [%d] %s%s%s\n", i, name ? name : "?",
                   i == qal_default_resampler ? " (default)" : "",
                   i == s_resampler_index ? " (active)" : "");
    }
}

/* HF1: the minimum working resources are part of accepting a provider.  Runs
 * inside QAL_Init's candidate loop, before any cvar callback is wired; a
 * provider that cannot give the stream source plus MIN_CHANNELS game sources
 * is released and the next candidate is tried. */
static bool AL_AcceptSources(char *err, size_t errlen)
{
    int i;

    /* Q2PRO-X 2026-05-22 — cap source-gen loop at `s_maxchannels`
     * cvar (default 64; raise via menu / console up to MAX_CHANNELS).
     * The driver may further limit us below the cvar — we accept
     * whatever count succeeded, remember the requested count for
     * `soundinfo` so the user can see "requested N, driver gave M". */
    int al_req = s_maxchannels ? s_maxchannels->integer : MAX_CHANNELS;
    if (al_req < 1) al_req = 1;
    if (al_req > MAX_CHANNELS) al_req = MAX_CHANNELS;
    s_maxchannels_requested_last = al_req;

    // generate source names
    qalGetError();
    s_stream = 0;
    qalGenSources(1, &s_stream);
    if (qalGetError() != AL_NO_ERROR || !s_stream) {
        s_stream = 0;
        Q_strlcpy(err, "no source for the music stream", errlen);
        return false;
    }
    bool limit_hit = false;
    for (i = 0; i < al_req; i++) {
        s_srcnums[i] = 0;
        qalGenSources(1, &s_srcnums[i]);
        if (qalGetError() != AL_NO_ERROR) {
            QAL_ForgetFailedSource(s_srcnums[i]);
            s_srcnums[i] = 0;
            limit_hit = true;
            break;
        }
    }

    /* HF1 round 5 (Defect 5): voice chat creates one source per participant
     * AFTER this, from the same driver.  Taking every source the driver has
     * (s_maxchannels 512 with OpenAL Soft's pool of 512, or the 256 of a
     * system OpenAL) left nothing for them and nobody in the room could be
     * heard.  Probe whether AL_VOICE_RESERVE sources exist beyond the game's
     * (always: through the 32-bit helper this also tells the transport the
     * driver's real limit, so it never hands out a source name the driver did
     * not create).
     *
     * HF1 round 6 (Fable round-5 review F1): game channels are given back for
     * voice ONLY when voice chat is on as sound starts.  With voice chat off
     * (the default) a driver with few sources keeps every channel it gave in
     * 1.6 Final; switching voice chat on later restarts sound once
     * (S_VoiceChatSwitchedOn) so the reserve is taken then. */
    bool voice_on = VC_WantsSoundSources();
    ALuint spare[AL_VOICE_RESERVE];
    int nspare = 0;
    if (!limit_hit) {
        for (; nspare < AL_VOICE_RESERVE; nspare++) {
            spare[nspare] = 0;
            qalGenSources(1, &spare[nspare]);
            if (qalGetError() != AL_NO_ERROR) {
                QAL_ForgetFailedSource(spare[nspare]);
                limit_hit = true;
                break;
            }
        }
    }
    s_voice_sources_reserved = 0;
    s_voice_sources_short = 0;
    if (limit_hit) {
        /* the driver's own limit: the stream source, the game's, the spares */
        QAL_NoteSourceCapacity(1 + i + nspare);
        int give = 0;
        if (voice_on) {
            give = AL_VOICE_RESERVE - nspare;
            if (give > i - MIN_CHANNELS)
                give = i - MIN_CHANNELS > 0 ? i - MIN_CHANNELS : 0;
        }
        if (give > 0) {
            qalDeleteSources(give, &s_srcnums[i - give]);
            memset(&s_srcnums[i - give], 0, give * sizeof(s_srcnums[0]));
            i -= give;
            s_voice_sources_reserved = nspare + give;
        }
        if (!voice_on)
            s_voice_sources_short = AL_VOICE_RESERVE - nspare;
    }
    if (nspare)
        qalDeleteSources(nspare, spare);

    Com_DPrintf("Got %d AL sources (requested %d, hard cap %d, voice chat %s, %d kept free for it, %d short)\n",
                i, al_req, MAX_CHANNELS, voice_on ? "on" : "off", s_voice_sources_reserved,
                s_voice_sources_short);

    if (i < MIN_CHANNELS) {
        if (i)
            qalDeleteSources(i, s_srcnums);
        memset(s_srcnums, 0, sizeof(s_srcnums));
        qalDeleteSources(1, &s_stream);
        s_stream = 0;
        Q_snprintf(err, errlen, "only %d sound sources (needs %d plus music)", i, MIN_CHANNELS);
        return false;
    }

    s_numchannels = i;
    return true;
}

static bool AL_Init(void)
{
    int i;

    i = QAL_Init(AL_AcceptSources);
    if (i < 0)
        goto fail0;
    s_merge_looping_minval = i + 1;

    /* Live OS default-device follow (PO 2026-07-10): grab the toggle (registered
     * in S_Init so the menu sees it) and snapshot the current default device name
     * so AL_CheckDeviceSwitch can detect a later OS switch. */
    s_auto_device_ref = Cvar_Get("s_auto_device", "1",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_dev_check_ms = Sys_Milliseconds();
    al_dev_restart_pending = false;     // fresh init: any in-flight follow completed
    al_dev_last_fail[0] = 0;
    AL_InitDefaultDeviceWatch();        // own COM + create the persistent enumerator once
    AL_CaptureDefaultDeviceName();      // snapshot the current default so a later switch shows

    /* Fix #4 (PO 2026-07-10): a SECOND default switch may have landed DURING
     * this restart — we just opened `al_default_dev`, but the OS default could
     * already have moved on again.  Re-read the OS default once; if it differs,
     * the endpoint is still in motion, so shorten the next follow poll (~200 ms
     * instead of ~1 s).  Leave `al_default_dev` at the just-opened id so
     * AL_CheckDeviceSwitch detects the newer default and follows it promptly. */
    if (al_default_dev[0]) {
        char again[sizeof(al_default_dev)];
        if (AL_GetOSDefaultDeviceId(again, sizeof(again))
            && strcmp(again, al_default_dev) != 0) {
            al_dev_check_ms = Sys_Milliseconds() - 800;   // next poll in ~200 ms
        }
    }

    Com_DPrintf("AL_VENDOR: %s\n", qalGetString(AL_VENDOR));
    Com_DPrintf("AL_RENDERER: %s\n", qalGetString(AL_RENDERER));
    Com_DPrintf("AL_VERSION: %s\n", qalGetString(AL_VERSION));
    Com_DDPrintf("AL_EXTENSIONS: %s\n", qalGetString(AL_EXTENSIONS));

    s_feedback_max_gain = AL_ProbeFeedbackMaxGain(s_srcnums[0]);

    s_volume->changed = s_volume_changed;
    s_volume_changed(s_volume);

    al_merge_looping = Cvar_Get("al_merge_looping", "1", 0);
    al_merge_looping->changed = al_merge_looping_changed;

    al_profile = Cvar_Get("al_profile", "0", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_profile->changed = al_restart_changed;

    // Resampler selection (AL_SOFT_source_resampler).
    al_resampler = Cvar_Get("al_resampler", "default", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_resampler->changed = al_restart_changed;
    s_resampler_index = AL_FindResamplerIndex(al_resampler->string);
    if (s_resampler_index < 0 && Q_stricmp(al_resampler->string, "default")) {
        Com_WPrintf("al_resampler: '%s' not found, using runtime default.\n", al_resampler->string);
        s_resampler_index = qal_default_resampler;
    }
    // Apply resampler to stream source.
    AL_ApplyResampler(s_stream);
    // Apply resampler to all game sources.
    for (i = 0; i < s_numchannels; i++)
        AL_ApplyResampler(s_srcnums[i]);

    Cmd_AddCommand("al_resampler_list", AL_ResamplerList_f);

    // Room acoustics: al_reverb is the canonical cvar; al_eax is the legacy alias.
    al_reverb          = Cvar_Get("al_reverb",          "0",   CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax             = Cvar_Get("al_eax",             "0",   CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_lerp_time= Cvar_Get("al_reverb_lerp_time","2.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_preset      = Cvar_Get("al_eax_preset",      "-1",  CVAR_Q2PROXCFG_GLOBAL);
    al_eax_wet         = Cvar_Get("al_eax_wet",         "0.80",CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_local_wet   = Cvar_Get("al_eax_local_wet",   "0.08",CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_occlusion   = Cvar_Get("al_eax_occlusion",   "1",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_explosion_wet   = Cvar_Get("al_eax_explosion_wet",   "1.00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_explosion_decay = Cvar_Get("al_eax_explosion_decay", "1.75", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_explosion_late  = Cvar_Get("al_eax_explosion_late",  "1.35", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_transport_wet   = Cvar_Get("al_eax_transport_wet",   "0.55", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_eax_debug       = Cvar_Get("al_eax_debug",       "0",   CVAR_Q2PROXCFG_GLOBAL);
    al_sound_profile   = Cvar_Get("al_sound_profile",  "0",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    // Post-preset user tuning multipliers (all default 1.0 = no change).
    al_reverb_reflections = Cvar_Get("al_reverb_reflections", "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_late        = Cvar_Get("al_reverb_late",        "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_decay       = Cvar_Get("al_reverb_decay",       "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_delay       = Cvar_Get("al_reverb_delay",       "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_hf          = Cvar_Get("al_reverb_hf",          "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_diffusion   = Cvar_Get("al_reverb_diffusion",   "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_reverb_reflections->changed = al_reverb_shaping_changed;
    al_reverb_late->changed        = al_reverb_shaping_changed;
    al_reverb_decay->changed       = al_reverb_shaping_changed;
    al_reverb_delay->changed       = al_reverb_shaping_changed;
    al_reverb_hf->changed          = al_reverb_shaping_changed;
    al_reverb_diffusion->changed   = al_reverb_shaping_changed;
    // Sync al_eax → al_reverb for backward compatibility (al_eax set in old config).
    if (al_eax->integer && !al_reverb->integer)
        Cvar_SetInteger(al_reverb, al_eax->integer, FROM_CODE);
    // True runtime alias: changing either syncs the other.
    al_reverb->changed = al_reverb_changed;
    al_eax->changed    = al_eax_changed;

    // Wire live-update callbacks (no snd_restart required for these).
    al_eax_preset->changed    = al_eax_preset_changed;
    al_eax_wet->changed            = al_eax_wet_changed;
    al_eax_local_wet->changed      = al_eax_local_wet_changed;
    al_eax_explosion_wet->changed    = al_eax_explosion_wet_changed;
    al_eax_explosion_decay->changed  = al_eax_explosion_tuning_changed;
    al_eax_explosion_late->changed   = al_eax_explosion_tuning_changed;
    al_eax_transport_wet->changed    = al_eax_transport_wet_changed;
    al_reverb_lerp_time->changed     = al_managed_dirty_changed;
    al_eax_occlusion->changed        = al_managed_dirty_changed;
    al_sound_profile->changed        = al_sound_profile_changed;

    // Binaural system: get local references (cvars already created in qal.c).
    al_binaural          = Cvar_Get("al_binaural",           "0", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_profile  = Cvar_Get("al_binaural_profile",   "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_encoding = Cvar_Get("al_binaural_encoding",  "0", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_hrtf_mode = Cvar_Get("al_binaural_hrtf_mode","0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_hrtf_size = Cvar_Get("al_binaural_hrtf_size","0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_binaural_crossfeed = Cvar_Get("al_binaural_crossfeed","0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    al_hrtf_compat       = Cvar_Get("al_hrtf",              "0", CVAR_Q2PROXCFG_GLOBAL);

    // Backward-compat sync: al_hrtf set in old config → sync to al_binaural.
    if (al_hrtf_compat->integer && !al_binaural->integer)
        Cvar_SetInteger(al_binaural, al_hrtf_compat->integer, FROM_CODE);

    // Wire callbacks.
    al_binaural->changed          = al_binaural_changed;
    al_binaural_encoding->changed = al_binaural_managed_changed;
    al_binaural_hrtf_mode->changed = al_binaural_managed_changed;
    al_binaural_hrtf_size->changed = al_binaural_managed_changed;
    al_binaural_crossfeed->changed = al_binaural_managed_changed;
    al_binaural_profile->changed  = al_binaural_profile_changed;
    al_hrtf_compat->changed       = al_hrtf_compat_changed;

    // Auto-restart callbacks for sound-engine cvars managed elsewhere.
    s_enable_ref = Cvar_Get("s_enable", "2", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_enable_ref->changed = al_restart_changed;
    s_khz_ref = Cvar_Get("s_khz", "44", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_khz_ref->changed = al_restart_changed;
    s_sampleformat_ref = Cvar_Get("s_sampleformat", "auto", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    s_sampleformat_ref->changed = al_restart_changed;

    // Prevent callbacks during init from queuing a restart.
    s_restart_queued = false;

    // Runtime commands.
    Cmd_AddCommand("al_binaural_info", AL_BinauralInfo_f);
    Cmd_AddCommand("al_reverb_info",   AL_ReverbInfo_f);
    Cmd_AddCommand("al_reverb_reload", AL_ReverbReload_f);

    s_loop_points = qalIsExtensionPresent("AL_SOFT_loop_points");
    s_source_spatialize = qalIsExtensionPresent("AL_SOFT_source_spatialize");
    s_supports_float = qalIsExtensionPresent("AL_EXT_float32");

    // init distance model (profile-dependent)
    AL_ApplyDistanceModel();

    // init stream source
    qalSourcef(s_stream, AL_ROLLOFF_FACTOR, 0.0f);
    qalSourcei(s_stream, AL_SOURCE_RELATIVE, AL_TRUE);
    if (s_source_spatialize)
        qalSourcei(s_stream, AL_SOURCE_SPATIALIZE_SOFT, AL_FALSE);

    if (qalIsExtensionPresent("AL_SOFT_direct_channels_remix"))
        qalSourcei(s_stream, AL_DIRECT_CHANNELS_SOFT, AL_REMIX_UNMATCHED_SOFT);
    else if (qalIsExtensionPresent("AL_SOFT_direct_channels"))
        qalSourcei(s_stream, AL_DIRECT_CHANNELS_SOFT, AL_TRUE);

    // init underwater lowpass filter
    if (qalGenFilters && qalGetEnumValue("AL_FILTER_LOWPASS")) {
        qalGenFilters(1, &s_underwater_filter);
        qalFilteri(s_underwater_filter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
        s_underwater_gain_hf->changed = s_underwater_gain_hf_changed;
        s_underwater_gain_hf_changed(s_underwater_gain_hf);
    }

    // init room acoustics (best-effort: failure does not abort audio)
    if (al_reverb->integer) {
        if (!AL_InitReverb())
            Com_WPrintf("al_reverb: EFX reverb unavailable on this runtime.\n");
    }

    /* HF1: backend init is over; with the 32-bit helper, alGetError stops
     * waiting for the driver's answer from here on (game frames never wait). */
    QAL_EndInit();

    Com_Printf("OpenAL initialized.\n");
    return true;

    /* HF1: source allocation moved into QAL_Init's candidate loop
     * (AL_AcceptSources), so nothing after the default-device watcher can fail
     * any more; the old fail1 path that balanced the watcher is gone with it. */
fail0:
    if (i == QAL_RESULT_PENDING)
        Com_Printf("Sound: waiting for the 32-bit audio helper.\n");
    else
        Com_EPrintf("Failed to initialize OpenAL: %s\n", Com_GetLastError());
    return false;
}

static void AL_Shutdown(void)
{
    Com_Printf("Shutting down OpenAL.\n");

    // must shut down reverb before deleting sources (it disconnects aux sends)
    AL_ShutdownReverb();

    if (s_numchannels) {
        // delete source names
        qalDeleteSources(s_numchannels, s_srcnums);
        memset(s_srcnums, 0, sizeof(s_srcnums));
        s_numchannels = 0;
    }

    if (s_stream) {
        AL_StreamStop();
        qalDeleteSources(1, &s_stream);
        s_stream = 0;
    }

    if (s_underwater_filter) {
        qalDeleteFilters(1, &s_underwater_filter);
        s_underwater_filter = 0;
    }

    s_underwater_flag = false;
    s_underwater_gain_hf->changed = NULL;
    s_volume->changed = NULL;
    al_merge_looping->changed = NULL;

    if (al_profile)       al_profile->changed       = NULL;
    if (al_resampler)     al_resampler->changed     = NULL;
    if (al_reverb)        al_reverb->changed        = NULL;
    if (al_eax)           al_eax->changed           = NULL;
    if (al_eax_preset)    al_eax_preset->changed    = NULL;
    if (al_eax_wet)            al_eax_wet->changed            = NULL;
    if (al_eax_local_wet)      al_eax_local_wet->changed      = NULL;
    if (al_eax_explosion_wet)    al_eax_explosion_wet->changed    = NULL;
    if (al_eax_explosion_decay)  al_eax_explosion_decay->changed  = NULL;
    if (al_eax_explosion_late)   al_eax_explosion_late->changed   = NULL;
    if (al_eax_transport_wet)    al_eax_transport_wet->changed    = NULL;
    if (al_reverb_lerp_time)     al_reverb_lerp_time->changed     = NULL;
    if (al_eax_occlusion)        al_eax_occlusion->changed        = NULL;
    if (al_sound_profile)        al_sound_profile->changed        = NULL;
    if (al_reverb_reflections) al_reverb_reflections->changed = NULL;
    if (al_reverb_late)        al_reverb_late->changed        = NULL;
    if (al_reverb_decay)       al_reverb_decay->changed       = NULL;
    if (al_reverb_delay)       al_reverb_delay->changed       = NULL;
    if (al_reverb_hf)          al_reverb_hf->changed          = NULL;
    if (al_reverb_diffusion)   al_reverb_diffusion->changed   = NULL;

    // Binaural callbacks.
    if (al_binaural)          al_binaural->changed          = NULL;
    if (al_binaural_encoding) al_binaural_encoding->changed = NULL;
    if (al_binaural_hrtf_mode) al_binaural_hrtf_mode->changed = NULL;
    if (al_binaural_hrtf_size) al_binaural_hrtf_size->changed = NULL;
    if (al_binaural_crossfeed) al_binaural_crossfeed->changed = NULL;
    if (al_binaural_profile)  al_binaural_profile->changed  = NULL;
    if (al_hrtf_compat)       al_hrtf_compat->changed       = NULL;

    // Auto-restart refs.
    if (s_enable_ref)       s_enable_ref->changed       = NULL;
    if (s_khz_ref)          s_khz_ref->changed          = NULL;
    if (s_sampleformat_ref) s_sampleformat_ref->changed = NULL;

    Cmd_RemoveCommand("al_binaural_info");
    Cmd_RemoveCommand("al_reverb_info");
    Cmd_RemoveCommand("al_reverb_reload");
    Cmd_RemoveCommand("al_resampler_list");

    // Release the persistent WASAPI enumerator and balance our CoInitializeEx.
    AL_ShutdownDefaultDeviceWatch();

    QAL_Shutdown();

    al_profile          = NULL;
    al_resampler        = NULL;
    al_reverb           = NULL;
    al_eax              = NULL;
    al_reverb_lerp_time = NULL;
    al_eax_preset       = NULL;
    al_eax_wet          = NULL;
    al_eax_local_wet    = NULL;
    al_eax_occlusion    = NULL;
    al_eax_explosion_wet   = NULL;
    al_eax_explosion_decay = NULL;
    al_eax_explosion_late  = NULL;
    al_eax_transport_wet   = NULL;
    al_eax_debug        = NULL;
    al_sound_profile    = NULL;
    al_reverb_reflections = NULL;
    al_reverb_late        = NULL;
    al_reverb_decay       = NULL;
    al_reverb_delay       = NULL;
    al_reverb_hf          = NULL;
    al_reverb_diffusion   = NULL;
    al_binaural           = NULL;
    al_binaural_profile   = NULL;
    al_binaural_encoding  = NULL;
    al_binaural_hrtf_mode = NULL;
    al_binaural_hrtf_size = NULL;
    al_binaural_crossfeed = NULL;
    al_hrtf_compat        = NULL;
    s_enable_ref          = NULL;
    s_khz_ref             = NULL;
    s_sampleformat_ref    = NULL;
    s_auto_device_ref     = NULL;
    al_default_dev[0]     = 0;
    /* Fix #1 (PO 2026-07-10): release the follow latches on EVERY teardown so a
     * failed reopen (AL_Init returning before it reaches its own clears) can
     * never leave them stuck TRUE.  A stuck al_dev_restart_pending would block
     * AL_CheckDeviceSwitch from ever re-queuing; a stuck s_restart_queued would
     * make AL_QueueRestart early-return forever.  AL_Init re-clears both on a
     * successful init as well. */
    al_dev_restart_pending = false;
    s_restart_queued       = false;
}

static ALenum AL_GetSampleFormat(int width, int channels)
{
    if (channels < 1 || channels > 2)
        return 0;

    switch (width) {
    case 1:
        return AL_FORMAT_MONO8 + (channels - 1) * 2;
    case 2:
        return AL_FORMAT_MONO16 + (channels - 1) * 2;
    case 4:
        if (!s_supports_float)
            return 0;
        return AL_FORMAT_MONO_FLOAT32 + (channels - 1);
    default:
        return 0;
    }
}

static sfxcache_t *AL_UploadSfx(sfx_t *s)
{
    int upload_width = s_info.width;
    const void *upload_data = s_info.data;
    void *float_buf = NULL;

    // Promote to float32 when requested and supported.
    if (s_supports_float && S_GetSampleFormat() == SFMT_FLOAT32 && upload_width <= 2) {
        int total = s_info.samples * s_info.channels;
        float_buf = S_Malloc(total * sizeof(float));
        float *dst = (float *)float_buf;
        if (upload_width == 2) {
            const int16_t *src = (const int16_t *)s_info.data;
            for (int i = 0; i < total; i++)
                dst[i] = src[i] / 32768.0f;
        } else {
            const uint8_t *src = (const uint8_t *)s_info.data;
            for (int i = 0; i < total; i++)
                dst[i] = (src[i] - 128) / 128.0f;
        }
        upload_data = float_buf;
        upload_width = 4;
    }

    ALsizei size = s_info.samples * upload_width * s_info.channels;
    ALenum format = AL_GetSampleFormat(upload_width, s_info.channels);
    ALuint buffer = 0;

    if (!format) {
        Com_SetLastError("Unsupported sample format");
        Z_Free(float_buf);
        goto fail;
    }

    qalGetError();
    qalGenBuffers(1, &buffer);
    if (qalGetError()) {
        Com_SetLastError("Failed to generate buffer");
        Z_Free(float_buf);
        goto fail;
    }

    qalBufferData(buffer, format, upload_data, size, s_info.rate);
    Z_Free(float_buf);
    if (qalGetError()) {
        Com_SetLastError("Failed to upload samples");
        qalDeleteBuffers(1, &buffer);
        goto fail;
    }

    // specify OpenAL-Soft style loop points
    if (s_info.loopstart > 0 && s_loop_points) {
        ALint points[2] = { s_info.loopstart, s_info.samples };
        qalBufferiv(buffer, AL_LOOP_POINTS_SOFT, points);
    }

    // allocate placeholder sfxcache
    sfxcache_t *sc = s->cache = S_Malloc(sizeof(*sc));
    sc->length = s_info.samples * 1000LL / s_info.rate; // in msec
    sc->loopstart = s_info.loopstart;
    sc->width = s_info.width;
    sc->channels = s_info.channels;
    sc->size = size;
    sc->bufnum = buffer;

    return sc;

fail:
    s->error = Q_ERR_LIBRARY_ERROR;
    return NULL;
}

static void AL_DeleteSfx(sfx_t *s)
{
    sfxcache_t *sc = s->cache;
    if (sc) {
        ALuint name = sc->bufnum;
        qalDeleteBuffers(1, &name);
    }
}

static int AL_GetBeginofs(float timeofs)
{
    return s_paintedtime + timeofs * 1000;
}

static void AL_Spatialize(channel_t *ch)
{
    // merged autosounds are handled differently
    if (ch->autosound && AL_UseMergedLooping())
        return;

    // anything coming from the view entity will always be full volume
    bool fullvolume = S_IsFullVolume(ch);

    // update fullvolume flag if needed
    if (ch->fullvolume != fullvolume) {
        if (s_source_spatialize) {
            qalSourcei(ch->srcnum, AL_SOURCE_SPATIALIZE_SOFT, !fullvolume);
        }
        qalSourcei(ch->srcnum, AL_SOURCE_RELATIVE, fullvolume);
        if (fullvolume) {
            qalSource3f(ch->srcnum, AL_POSITION, 0, 0, 0);
        } else if (ch->fixed_origin) {
            qalSource3f(ch->srcnum, AL_POSITION, AL_UnpackVector(ch->origin));
        }
        ch->fullvolume = fullvolume;
    }

    // update position if needed
    if (!ch->fixed_origin && !ch->fullvolume) {
        vec3_t origin;
        CL_GetEntitySoundOrigin(ch->entnum, origin);
        qalSource3f(ch->srcnum, AL_POSITION, AL_UnpackVector(origin));
    }
}

static void AL_StopChannel(channel_t *ch)
{
    if (!ch->sfx)
        return;

    RocketDiag_Log("AL_STOP", "source=%u channel=%d sfx=%s loop=%d ent=%d",
        ch->srcnum, (int)(ch-s_channels), ch->sfx->name, ch->autosound, ch->entnum);

#if USE_DEBUG
    if (s_show->integer > 1)
        Com_Printf("%s: %s\n", __func__, ch->sfx->name);
#endif

    // stop it
    qalSourceStop(ch->srcnum);
    qalSourcei(ch->srcnum, AL_BUFFER, AL_NONE);
    // Merged/ambient loops can reuse this source without AL_PlayChannel.
    qalSourcef(ch->srcnum, AL_MAX_GAIN, 1.0f);
    // Clear any per-source filters so they don't carry into the next user of this slot.
    qalSourcei(ch->srcnum, AL_DIRECT_FILTER, AL_FILTER_NULL);
    qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    memset(ch, 0, sizeof(*ch));
}

static void AL_PlayChannel(channel_t *ch)
{
    sfxcache_t *sc = ch->sfx->cache;

#if USE_DEBUG
    if (s_show->integer > 1)
        Com_Printf("%s: %s\n", __func__, ch->sfx->name);
#endif

    ch->srcnum = s_srcnums[ch - s_channels];
    qalGetError();
    qalSourcei(ch->srcnum, AL_BUFFER, sc->bufnum);
    qalSourcei(ch->srcnum, AL_LOOPING, ch->autosound || sc->loopstart >= 0);
    AL_SetChannelGain(ch->srcnum, ch->weapon_group, ch->master_vol);
    if (al_profile->integer >= 1) {
        // R1Q2-like: inverse distance, reference distance from raw attenuation
        // playsounds: 240/attn wu (ATTN_NORM=240, IDLE=120, STATIC=80)
        // autosounds: 72 wu (r1q2 distanceMult=0.3 → 240*0.3)
        qalSourcef(ch->srcnum, AL_REFERENCE_DISTANCE, ch->al_refdist);
        qalSourcef(ch->srcnum, AL_MAX_DISTANCE,       8192.0f);
        qalSourcef(ch->srcnum, AL_ROLLOFF_FACTOR,     1.0f);
    } else {
        // Q2PRO default: linear distance clamped.
        // DMA spatialization: gain = master_vol * (1.0 - dist * dist_mult), clamped.
        // So DMA effective range = 1/dist_mult wu from origin.
        // Match this in OpenAL linear model by setting max_distance accordingly.
        float ref_dist = SOUND_FULLVOLUME;
        float max_dist;
        float rolloff;
        if (ch->dist_mult > 0.0001f) {
            // Effective audible range matching DMA: SOUND_FULLVOLUME + 1/dist_mult
            max_dist = ref_dist + 1.0f / ch->dist_mult;
            if (max_dist > 8192.0f) max_dist = 8192.0f;
            rolloff = 1.0f;
        } else {
            max_dist = 8192.0f;
            rolloff = 0.0f;  // no attenuation (global sound)
        }
        qalSourcef(ch->srcnum, AL_REFERENCE_DISTANCE, ref_dist);
        qalSourcef(ch->srcnum, AL_MAX_DISTANCE,       max_dist);
        qalSourcef(ch->srcnum, AL_ROLLOFF_FACTOR,     rolloff);
    }

    ALuint diag_reverb_slot = 0;
    // Route to reverb slot based on source class.
    if (AL_RoomEnabled()) {
        bool is_local = S_IsFullVolume(ch);
        if (is_local) {
            if (s_local_slot) {
                diag_reverb_slot = s_local_slot;
                qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER,
                            (ALint)s_local_slot, 0, AL_FILTER_NULL);
            } else {
                diag_reverb_slot = s_eax_slot;
                ALuint send_filter = s_local_wet_filter ? s_local_wet_filter : (ALuint)AL_FILTER_NULL;
                qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER,
                            (ALint)s_eax_slot, 0, (ALint)send_filter);
            }
            if (al_eax_debug->integer >= 2)
                Com_Printf("al_reverb: route=LOCAL ent=%d dm=%.4f %s\n",
                           ch->entnum, ch->dist_mult, ch->sfx->name);
        } else if (s_explosion_slot && !ch->autosound && AL_IsExplosionSfx(ch->sfx->name)) {
            diag_reverb_slot = s_explosion_slot;
            // Explosion source → explosion slot (derived effect with longer tail).
            qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER,
                        (ALint)s_explosion_slot, 0, AL_FILTER_NULL);
            if (al_eax_debug->integer >= 2)
                Com_Printf("al_reverb: route=EXPLOSION %s\n", ch->sfx->name);
        } else if (s_transport_slot && AL_IsTransportEmitter(ch)) {
            diag_reverb_slot = s_transport_slot;
            // Transport / looping world emitter → transport slot.
            qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER,
                        (ALint)s_transport_slot, 0, AL_FILTER_NULL);
            if (al_eax_debug->integer >= 2)
                Com_Printf("al_reverb: route=TRANSPORT %s\n", ch->sfx->name);
        } else {
            diag_reverb_slot = s_eax_slot;
            // World source: full reverb + graded occlusion on direct path.
            qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER,
                        (ALint)s_eax_slot, 0, AL_FILTER_NULL);
            if (al_eax_debug->integer >= 2)
                Com_Printf("al_reverb: route=WORLD ent=%d dm=%.4f auto=%d %s\n",
                           ch->entnum, ch->dist_mult, ch->autosound, ch->sfx->name);
            if (al_eax_occlusion->integer && s_occlusion_filter
                    && !ch->autosound && !S_IsUnderWater() && cl.bsp) {
                vec3_t src_origin;
                if (ch->fixed_origin)
                    VectorCopy(ch->origin, src_origin);
                else
                    CL_GetEntitySoundOrigin(ch->entnum, src_origin);
                trace_t occ_tr;
                CL_Trace(&occ_tr, listener_origin, src_origin,
                         vec3_origin, vec3_origin, MASK_SOLID);
                if (occ_tr.fraction < 0.95f) {
                    // Graded occlusion: closer wall → stronger muffling.
                    float frac = Q_clipf(1.0f - occ_tr.fraction, 0.0f, 1.0f);
                    float gain   = 1.0f - frac * 0.70f;  // 0.30 .. 1.00
                    float gainHF = 1.0f - frac * 0.80f;  // 0.20 .. 1.00
                    qalFilterf(s_occlusion_filter, AL_LOWPASS_GAIN,   gain);
                    qalFilterf(s_occlusion_filter, AL_LOWPASS_GAINHF, gainHF);
                    qalSourcei(ch->srcnum, AL_DIRECT_FILTER, (ALint)s_occlusion_filter);
                }
            }
        }
    } else {
        qalSource3i(ch->srcnum, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    }

    // force update
    ch->fullvolume = -1;
    AL_Spatialize(ch);

    // play it
    qalSourcePlay(ch->srcnum);
    if (RocketDiag_Enabled() && ch->weapon_group == WSG_HITSOUND) {
        ALfloat gain = 0, max_gain = 0;
        qalGetSourcef(ch->srcnum, AL_GAIN, &gain);
        qalGetSourcef(ch->srcnum, AL_MAX_GAIN, &max_gain);
        RocketDiag_Log("AL_HIT_GAIN", "source=%u gain=%.3f maxgain=%.3f",
            ch->srcnum, gain, max_gain);
    }
    ALenum play_error = qalGetError();
    RocketDiag_Log("AL_PLAY", "source=%u channel=%d sfx=%s loop=%d ent=%d pos=%.3f,%.3f,%.3f room=%d local=%d reverbslot=%u worldslot=%u localslot=%u error=%d",
        ch->srcnum, (int)(ch-s_channels), ch->sfx->name, ch->autosound, ch->entnum,
        ROCKET_DIAG_XYZ(ch->origin), AL_RoomEnabled(), S_IsFullVolume(ch), diag_reverb_slot, s_eax_slot, s_local_slot, play_error);
    if (play_error != AL_NO_ERROR) {
        AL_StopChannel(ch);
    }
}

static void AL_IssuePlaysounds(void)
{
    // start any playsounds
    while (1) {
        playsound_t *ps = PS_FIRST(&s_pendingplays);
        if (PS_TERM(ps, &s_pendingplays))
            break;  // no more pending sounds
        if (ps->begin > s_paintedtime)
            break;
        S_IssuePlaysound(ps);
    }
}

static void AL_StopAllSounds(void)
{
    int         i;
    channel_t   *ch;

    for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
        if (!ch->sfx)
            continue;
        AL_StopChannel(ch);
    }
}

static channel_t *AL_FindLoopingSound(int entnum, const sfx_t *sfx)
{
    int         i;
    channel_t   *ch;

    for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
        if (!ch->autosound)
            continue;
        if (entnum && ch->entnum != entnum)
            continue;
        if (ch->sfx != sfx)
            continue;
        return ch;
    }

    return NULL;
}

static void AL_MergeLoopSounds(void)
{
    int         i, j;
    int         sounds[MAX_EDICTS];
    float       left, right, left_total, right_total, vol, att;
    float       pan, pan2, gain;
    channel_t   *ch;
    sfx_t       *sfx;
    sfxcache_t  *sc;
    int         num;
    centity_state_t *ent;
    vec3_t      origin;

    if (!S_BuildSoundList(sounds))
        return;

    for (i = 0; i < cl.frame.numEntities; i++) {
        if (!sounds[i])
            continue;

        sfx = S_SfxForHandle(cl.sound_precache[sounds[i]]);
        if (!sfx)
            continue;       // bad sound effect
        sc = sfx->cache;
        if (!sc)
            continue;

        num = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        ent = &cl.entityStates[num];

        {
            weapon_sound_group_t lwsg = S_ClassifyWeaponSound(sfx->name);
            if (lwsg == WSG_NONE) lwsg = WSG_AMBIENT;
            vol = S_GetEntityLoopVolume(ent) * S_GetWeaponGain(lwsg);
        }
        att = S_GetEntityLoopDistMult(ent);

        // find the total contribution of all sounds of this type
        CL_GetEntitySoundOrigin(ent->number, origin);
        S_SpatializeOrigin(origin, vol, att,
                           &left_total, &right_total,
                           S_GetEntityLoopStereoPan(ent));
        for (j = i + 1; j < cl.frame.numEntities; j++) {
            if (sounds[j] != sounds[i])
                continue;
            sounds[j] = 0;  // don't check this again later

            num = (cl.frame.firstEntity + j) & PARSE_ENTITIES_MASK;
            ent = &cl.entityStates[num];

            CL_GetEntitySoundOrigin(ent->number, origin);
            S_SpatializeOrigin(origin,
                               S_GetEntityLoopVolume(ent),
                               S_GetEntityLoopDistMult(ent),
                               &left, &right,
                               S_GetEntityLoopStereoPan(ent));
            left_total += left;
            right_total += right;
        }

        if (left_total == 0 && right_total == 0)
            continue;       // not audible

        left_total = min(1.0f, left_total);
        right_total = min(1.0f, right_total);

        gain = left_total + right_total;

        pan  = (right_total - left_total) / (left_total + right_total);
        pan2 = -sqrtf(1.0f - pan * pan);

        ch = AL_FindLoopingSound(0, sfx);
        if (ch) {
            qalSourcef(ch->srcnum, AL_GAIN, gain);
            qalSource3f(ch->srcnum, AL_POSITION, pan, 0.0f, pan2);
            ch->autoframe = s_framecount;
            ch->end = s_paintedtime + sc->length;
            continue;
        }

        // allocate a channel
        ch = S_PickChannel(0, 0);
        if (!ch)
            continue;

        ch->srcnum = s_srcnums[ch - s_channels];
        qalGetError();
        qalSourcei(ch->srcnum, AL_BUFFER, sc->bufnum);
        qalSourcei(ch->srcnum, AL_LOOPING, AL_TRUE);
        qalSourcei(ch->srcnum, AL_SOURCE_RELATIVE, AL_TRUE);
        if (s_source_spatialize) {
            qalSourcei(ch->srcnum, AL_SOURCE_SPATIALIZE_SOFT, AL_TRUE);
        }
        qalSourcef(ch->srcnum, AL_ROLLOFF_FACTOR, 0.0f);
        qalSourcef(ch->srcnum, AL_GAIN, gain);
        qalSource3f(ch->srcnum, AL_POSITION, pan, 0.0f, pan2);

        ch->autosound = true;   // remove next frame
        ch->autoframe = s_framecount;
        ch->sfx = sfx;
        ch->entnum = ent->number;
        ch->master_vol = vol;
        ch->dist_mult = att;
        ch->end = s_paintedtime + sc->length;

        // play it
        qalSourcePlay(ch->srcnum);
        if (qalGetError() != AL_NO_ERROR) {
            AL_StopChannel(ch);
        }
    }
}

static void AL_AddLoopSounds(void)
{
    int         i;
    int         sounds[MAX_EDICTS];
    channel_t   *ch, *ch2;
    sfx_t       *sfx;
    sfxcache_t  *sc;
    int         num;
    centity_state_t *ent;

    if (!S_BuildSoundList(sounds))
        return;

    for (i = 0; i < cl.frame.numEntities; i++) {
        if (!sounds[i])
            continue;

        sfx = S_SfxForHandle(cl.sound_precache[sounds[i]]);
        if (!sfx)
            continue;       // bad sound effect
        sc = sfx->cache;
        if (!sc)
            continue;

        num = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        ent = &cl.entityStates[num];

        ch = AL_FindLoopingSound(ent->number, sfx);
        if (ch) {
            ch->autoframe = s_framecount;
            ch->end = s_paintedtime + sc->length;
            // Update gain every frame so volume cvars (s_ambient_volume etc.) apply live
            float new_vol = S_GetEntityLoopVolume(ent) * S_GetWeaponGain(ch->weapon_group);
            if (ch->master_vol != new_vol) {
                ch->master_vol = new_vol;
                qalSourcef(ch->srcnum, AL_GAIN, new_vol);
            }
            continue;
        }

        // allocate a channel
        ch = S_PickChannel(0, 0);
        if (!ch)
            continue;

        // attempt to synchronize with existing sounds of the same type
        ch2 = AL_FindLoopingSound(0, sfx);
        if (ch2) {
            /* HF1: one facade call; the 32-bit helper copies the offset in
             * its own process instead of a get/set round trip. */
            QAL_CopySampleOffset(ch2->srcnum, s_srcnums[ch - s_channels]);
        }

        ch->autosound = true;   // remove next frame
        ch->autoframe = s_framecount;
        ch->sfx = sfx;
        ch->entnum = ent->number;
        ch->weapon_group = S_ClassifyWeaponSound(sfx->name);
        if (ch->weapon_group == WSG_NONE)
            ch->weapon_group = WSG_AMBIENT;
        ch->master_vol = S_GetEntityLoopVolume(ent) * S_GetWeaponGain(ch->weapon_group);
        ch->dist_mult = S_GetEntityLoopDistMult(ent);
        ch->end = s_paintedtime + sc->length;
        // r1q2 uses distanceMult=0.3 for loops → ref=240*0.3=72wu
        ch->al_refdist = 72.0f;

        AL_PlayChannel(ch);
    }
}

/* Q2PRO-X: client-driven ambient loops (AVFX rain bed, wind, etc.).
 * Identical refresh-or-allocate flow to AL_AddLoopSounds, but with
 * listener-relative positioning (no spatialization, no distance
 * attenuation) and the loop list comes from the client API rather
 * than server entity state.  Uses entnum=0 to distinguish from
 * entity-attached loops in AL_FindLoopingSound. */
static void AL_AddAmbientLoops(void)
{
    /* Q2PRO-X 2026-05-23 — removed early `if (s_num_ambient_loops <= 0)
     * return;` here.  That returned BEFORE the stale-cleanup pass at
     * the bottom of the function ran, so if AVFX legitimately submitted
     * ZERO loops (no profile + no storm + audio cvars off) the
     * cleanup never executed and old reserved channels (wind/rain/etc.)
     * kept playing forever.  PO 2026-05-23 condump 1 confirmed:
     * `submitted_loops=0` yet `[503] AMBIENT layer=wind` still active.
     * With the early-return removed the loop body just iterates 0
     * times and the cleanup gate `s_avfx_audio_ran_this_frame` does
     * its job. */
    for (int i = 0; i < s_num_ambient_loops; i++) {
        const ambient_loop_t *loop = &s_ambient_loops[i];
        sfx_t *sfx = loop->sfx;
        if (!sfx)
            continue;
        sfxcache_t *sc = sfx->cache;
        if (!sc)
            continue;

        int layer = loop->layer;
        float vol = loop->volume;
        weapon_sound_group_t wsg = layer == MENU_WEATHER_LAYER ? WSG_INTERFACE : S_ClassifyWeaponSound(sfx->name);
        if (wsg == WSG_NONE)
            wsg = WSG_AMBIENT;
        vol *= S_GetWeaponGain(wsg);
        if (vol <= 0.0f)
            continue;

        /* Q2PRO-X 2026-05-01 — layer-tagged ambient loops use a
         * RESERVED channel (S_PickAmbientChannel) so normal
         * one-shots can't evict the bed.  Untagged legacy
         * callers fall back to the original "shared pool" path. */
        channel_t *ch = NULL;
        if (layer != AVFX_AMBIENT_NONE) {
            ch = S_PickAmbientChannel(layer);
            if (!ch)
                continue;   /* not enough channels — silent OK */
        } else {
            ch = AL_FindLoopingSound(0, sfx);
            if (ch) {
                ch->autoframe = s_framecount;
                ch->end = s_paintedtime + sc->length;
                if (ch->master_vol != vol) {
                    ch->master_vol = vol;
                    qalSourcef(ch->srcnum, AL_GAIN, vol);
                }
                continue;
            }
            ch = S_PickChannel(0, 0);
            if (!ch)
                continue;
        }

        /* If a layer-reserved channel already had this sfx
         * playing, just refresh state — no need to rebuild the
         * AL source.  Layer reservation makes the channel
         * stable across frames; refresh frames just bump
         * autoframe + end + adjust gain. */
        if (layer != AVFX_AMBIENT_NONE && ch->sfx == sfx) {
            ch->autoframe = s_framecount;
            ch->end       = s_paintedtime + sc->length;
            ch->fixed_origin = loop->positional;
            ch->dist_mult = loop->positional ? loop->attenuation * 0.0005f : 0.0f;
            ch->al_refdist = loop->positional ? 240.0f / loop->attenuation : 0.0f;
            if (loop->positional)
                VectorCopy(loop->origin, ch->origin);
            if (ch->master_vol != vol) {
                ch->master_vol = vol;
                qalSourcef(ch->srcnum, AL_GAIN, vol);
            }
            /* Position, listener-relative mode and panning are live state. */
            ch->fullvolume = (byte)-1;
            AL_Spatialize(ch);
            continue;
        }

        /* New channel (or sfx changed within layer).  Stop any
         * previous source before reconfiguring. */
        if (ch->sfx) {
            qalSourceStop(ch->srcnum);
        }

        ch->autosound    = true;
        ch->autoframe    = s_framecount;
        ch->sfx          = sfx;
        ch->entnum       = 0;
        ch->weapon_group = wsg;
        ch->master_vol   = vol;
        ch->fixed_origin = loop->positional;
        ch->dist_mult    = loop->positional ? loop->attenuation * 0.0005f : 0.0f;
        ch->al_refdist   = loop->positional ? 240.0f / loop->attenuation : 0.0f;
        if (loop->positional)
            VectorCopy(loop->origin, ch->origin);
        ch->end          = s_paintedtime + sc->length;
        if (layer != AVFX_AMBIENT_NONE) {
            ch->ambient_reserved = true;
            ch->ambient_layer    = layer;
        }
        AL_PlayChannel(ch);
    }

    /* Q2PRO-X 2026-05-01 — clean up reserved channels whose layer
     * was NOT submitted in s_ambient_loops this frame.  Stale
     * path for ambient reservations; the AL channel-update loop
     * intentionally skips reserved channels so a single missed
     * AVFX frame doesn't tear down the bed via autoframe mismatch
     * (that was the "rain only audible while menu open" PO
     * regression — `SYNC_SLEEP_10` calls S_Update without going
     * through CL_AddEntities, so CL_AVFX_UpdateAudio doesn't run
     * and s_ambient_loops is empty).
     *
     * Gate: `s_avfx_audio_ran_this_frame` (set by CL_AVFX_UpdateAudio
     * past its early-return guards).  When that flag is true, AVFX
     * had a real opportunity to submit ambient loops; any layer NOT
     * submitted is intentionally off and the reserved channel must
     * stop.  When the flag is false (AVFX didn't run, e.g. SYNC_SLEEP
     * paint pass), reservations stay alive — that's the desired
     * behaviour for transient frame skips.  An earlier `s_num_ambient
     * _loops > 0` gate broke when AVFX legitimately submitted ZERO
     * loops (no profile + no storm + all audio cvars off) — old
     * wind channels persisted forever.  PO 2026-05-23 smoke. */
    if (s_avfx_audio_ran_this_frame) {
        for (int ch_i = 0; ch_i < s_numchannels; ch_i++) {
            channel_t *cha = &s_channels[ch_i];
            if (!cha->ambient_reserved)
                continue;
            bool seen = false;
            for (int al_i = 0; al_i < s_num_ambient_loops; al_i++) {
                if (s_ambient_loops[al_i].layer == cha->ambient_layer) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                AL_StopChannel(cha);
            }
        }
    }
}

#define MAX_STREAM_BUFFERS  32
static int s_stream_samples;
static int s_stream_frames[MAX_STREAM_BUFFERS];
static unsigned s_stream_head, s_stream_tail;

static void AL_StreamUpdate(void)
{
    ALint num_buffers = 0;
    qalGetSourcei(s_stream, AL_BUFFERS_PROCESSED, &num_buffers);

    while (num_buffers > 0) {
        ALuint buffers[MAX_STREAM_BUFFERS];
        ALsizei n = min(num_buffers, q_countof(buffers));
        Q_assert(s_stream_buffers >= n);

        qalSourceUnqueueBuffers(s_stream, n, buffers);
        qalDeleteBuffers(n, buffers);

        for (int i = 0; i < n; i++)
            s_stream_samples -= s_stream_frames[s_stream_head++ % MAX_STREAM_BUFFERS];
        s_stream_buffers -= n;
        num_buffers -= n;
    }
}

static void AL_StreamStop(void)
{
    /* The pure query: asking for the GAIN here would release the fade and
     * join the worker from inside the audio path, which is the deadlock. */
    if (Cvar_VariableInteger("s_q2px_fade_trace") && S_Q2PX_MapLoadFadeActive())
        /* A stop at DONE is the transition being consumed, which is the whole
         * point; a stop before that is the cut this feature exists to remove.
         * Reporting both with the same words made a correct handover read like
         * the defect. */
        Com_Printf("[FADE] the raw stream was stopped %s\n",
                   S_Q2PX_MapLoadFadeDone() ? "at silence, as the transition"
                                            : "WHILE THE RAMP WAS STILL RUNNING");
    qalSourceStop(s_stream);
    AL_StreamUpdate();
    Q_assert(!s_stream_buffers);
    s_stream_paused = false;
    s_stream_running = false;
}

static void AL_StreamPause(bool paused)
{
    s_stream_paused = paused;

    /* Focus controls listener gain, not the music timeline. Only explicit
     * user/demo pause may freeze the raw stream. */
    ALint state = 0;
    qalGetSourcei(s_stream, AL_SOURCE_STATE, &state);

    if (paused && state == AL_PLAYING)
        qalSourcePause(s_stream);

    if (!paused && state != AL_PLAYING && s_stream_buffers)
        qalSourcePlay(s_stream);
}

static int AL_NeedRawSamples(void)
{
    return s_stream_buffers < MAX_STREAM_BUFFERS ? MAX_RAW_SAMPLES : 0;
}

static int AL_HaveRawSamples(void)
{
    /* Buffers are variable-length. Count actual frames, including playback
     * progress, so short ambient blocks do not starve until the queue empties. */
    ALint offset = 0;
    qalGetSourcei(s_stream, AL_SAMPLE_OFFSET, &offset);
    return max(0, s_stream_samples - offset);
}

static bool AL_RawSamples(int samples, int rate, int width, int channels, const void *data, float volume)
{
    ALenum format = AL_GetSampleFormat(width, channels);
    if (!format)
        return false;

    if (AL_NeedRawSamples()) {
        ALuint buffer = 0;

        qalGetError();
        qalGenBuffers(1, &buffer);
        if (qalGetError())
            return false;

        qalBufferData(buffer, format, data, samples * width * channels, rate);
        if (qalGetError()) {
            qalDeleteBuffers(1, &buffer);
            return false;
        }

        qalSourceQueueBuffers(s_stream, 1, &buffer);
        if (qalGetError()) {
            qalDeleteBuffers(1, &buffer);
            return false;
        }
        s_stream_frames[s_stream_tail++ % MAX_STREAM_BUFFERS] = samples;
        s_stream_samples += samples;
        s_stream_buffers++;
    }

    pthread_mutex_lock(&s_stream_gain_lock);
    s_stream_volume = volume;
    pthread_mutex_unlock(&s_stream_gain_lock);
    AL_ApplyStreamGain_();

    ALint state = AL_PLAYING;
    qalGetSourcei(s_stream, AL_SOURCE_STATE, &state);
    /* Keep draining music while focus-muted, but never undo a manual/demo
     * pause merely because a producer queued another buffer. */
    if (!s_stream_paused && state != AL_PLAYING) {
        /* HF1 diagnostics: a stopped stream that still had queued audio
         * before this batch ran dry - an underrun the listener hears. */
        if (state == AL_STOPPED && s_stream_running)
            s_stream_underruns++;
        s_stream_running = true;
        qalSourcePlay(s_stream);
    }
    return true;
}

/* Q2PRO-X: the map-load fade drives this every frame.  AL_GAIN is a property
 * of the source, so it applies to everything already queued - which is exactly
 * what a fade needs and what per-submission gain could not do. */
static void AL_SetStreamGain(float gain)
{
    pthread_mutex_lock(&s_stream_gain_lock);
    s_stream_fade = gain;
    pthread_mutex_unlock(&s_stream_gain_lock);
    AL_ApplyStreamGain_();
}

static void AL_UpdateUnderWater(void)
{
    bool underwater = S_IsUnderWater();
    ALint filter = 0;

    if (!s_underwater_filter)
        return;

    if (s_underwater_flag == underwater)
        return;

    if (underwater)
        filter = s_underwater_filter;

    for (int i = 0; i < s_numchannels; i++)
        qalSourcei(s_srcnums[i], AL_DIRECT_FILTER, filter);

    s_underwater_flag = underwater;
}

static void AL_Activate(void)
{
    S_StopAllSounds();
    s_volume_changed(s_volume);
    AL_StreamPause(s_stream_paused);
}

static void AL_Update(void)
{
    int         i;
    channel_t   *ch;
    ALfloat     orientation[6];

    /* Follow an OS default-device switch live (throttled ~1/sec inside). */
    AL_CheckDeviceSwitch();

    if (!s_active) {
        /* Free consumed music buffers in the background too. Otherwise the
         * queue fills once, decoding stalls and focus restores stale audio. */
        AL_StreamUpdate();
        return;
    }

    // handle time wraparound. FIXME: get rid of this?
    i = cls.realtime & MASK(30);
    if (i < s_paintedtime)
        S_StopAllSounds();
    s_paintedtime = i;

    // set listener parameters
    qalListener3f(AL_POSITION, AL_UnpackVector(listener_origin));
    AL_CopyVector(listener_forward, orientation);
    AL_CopyVector(listener_up, orientation + 3);
    qalListenerfv(AL_ORIENTATION, orientation);

    AL_UpdateUnderWater();
    if (AL_RoomEnabled())
        AL_UpdateReverb();

    // update spatialization for dynamic sounds
    for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
        if (!ch->sfx)
            continue;

        /* Q2PRO-X 2026-05-01 — reserved AVFX ambient channels are
         * NOT autoframe-tracked here.  The original autoframe ==
         * s_framecount check kills any autosound channel that
         * missed a single update tick; that's too strict for
         * persistent layer reservations because:
         *   - SCR_UpdateScreen / V_RenderView is the only path
         *     that calls CL_AVFX_UpdateAudio (via CL_AddEntities);
         *   - the SYNC_SLEEP_10 fallback in main.c calls
         *     S_Update() directly without the entities pass, so
         *     CL_AVFX_UpdateAudio never runs — yet AL_Update IS
         *     called and the channel update loop kills the
         *     ambient bed because autoframe doesn't match.
         *   - When the user opens the menu / console and the
         *     game throttles its render path, this manifested
         *     as "rain only audible while menu open" (PO repro).
         *
         * Reserved ambient channels are now cleaned up by the
         * dedicated stale-layer pass at the bottom of
         * AL_AddAmbientLoops instead. */
        if (ch->ambient_reserved) {
            AL_Spatialize(ch);
            continue;
        }

        if (ch->autosound) {
            // autosounds are regenerated fresh each frame
            if (ch->autoframe != s_framecount) {
                AL_StopChannel(ch);
                continue;
            }
        } else {
            ALenum state = AL_STOPPED;
            qalGetSourcei(ch->srcnum, AL_SOURCE_STATE, &state);
            if (state == AL_STOPPED) {
                AL_StopChannel(ch);
                continue;
            }
        }

#if USE_DEBUG
        if (s_show->integer) {
            ALfloat offset = 0;
            qalGetSourcef(ch->srcnum, AL_SAMPLE_OFFSET, &offset);
            Com_Printf("%d %.1f %.1f %s\n", i, ch->master_vol, offset, ch->sfx->name);
        }
#endif

        AL_Spatialize(ch);  // respatialize channel
    }

    s_framecount++;

    // add loopsounds
    if (AL_UseMergedLooping()) {
        AL_MergeLoopSounds();
    } else {
        AL_AddLoopSounds();
    }

    // Q2PRO-X: client-driven ambient loops (AVFX environmental beds).
    AL_AddAmbientLoops();

    AL_IssuePlaysounds();

    AL_StreamUpdate();
}

/* Q2PRO-X: pause / resume EVERY active OpenAL source attached to the
 * channel array.  Called when a demo enters/leaves paused state so
 * audio stops mid-stream and resumes from the same sample position
 * (alSourcePause + alSourcePlay, NOT alSourceStop, which would lose
 * playback offset). Idempotent — checks the source's AL_SOURCE_STATE
 * and only flips when needed. */
static void AL_PauseAllChannels(bool paused)
{
    if (!s_numchannels) return;
    for (int i = 0; i < s_numchannels; i++) {
        /* Q2PRO-X 2026-05-01 — AVFX ambient beds (rain / wind /
         * snow_wind / water_murmur / etc.) are environmental and
         * should keep playing even while the game is paused
         * (single-player menu / console open).  Skipping them
         * here also prevents the visible PO bug where the rain
         * loop appeared to invert with menu state — pause/unpause
         * timing relative to channel allocation produced spurious
         * "audible only while menu open" behaviour. */
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved)
            continue;
        ALuint src = s_srcnums[i];
        if (!src) continue;
        ALint state = 0;
        qalGetSourcei(src, AL_SOURCE_STATE, &state);
        if (paused) {
            if (state == AL_PLAYING)
                qalSourcePause(src);
        } else {
            if (state == AL_PAUSED)
                qalSourcePlay(src);
        }
    }
}

const sndapi_t snd_openal = {
    .init = AL_Init,
    .shutdown = AL_Shutdown,
    .update = AL_Update,
    .activate = AL_Activate,
    .sound_info = AL_SoundInfo,
    .upload_sfx = AL_UploadSfx,
    .delete_sfx = AL_DeleteSfx,
    .raw_samples = AL_RawSamples,
    .need_raw_samples = AL_NeedRawSamples,
    .have_raw_samples = AL_HaveRawSamples,
    .raw_playback_delay = AL_HaveRawSamples,
    .drop_raw_samples = AL_StreamStop,
    .pause_raw_samples = AL_StreamPause,
    .set_raw_gain = AL_SetStreamGain,
    .get_begin_ofs = AL_GetBeginofs,
    .play_channel = AL_PlayChannel,
    .stop_channel = AL_StopChannel,
    .stop_all_sounds = AL_StopAllSounds,
    .get_sample_rate = QAL_GetSampleRate,
    .pause_all_channels = AL_PauseAllChannels,
};
