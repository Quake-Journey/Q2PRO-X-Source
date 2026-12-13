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
// snd_main.c -- common sound functions

#include "sound.h"
#include "../health_ambient.h"
#include "../ghost.h"
#include "../voicechat.h"
#include "client/ui.h"      /* the menu mute button's gain */
#if USE_OPENAL
#include "qal.h"
#include "qal_bridge.h"
#endif
#include <pthread.h>
#include <stdatomic.h>

// =======================================================================
// Internal sound data & structures
// =======================================================================

unsigned    s_registration_sequence;
static char menu_weather_bed[MAX_QPATH];
static qhandle_t menu_weather_handle;

channel_t   s_channels[MAX_CHANNELS];
int         s_numchannels;

sndstarted_t    s_started;
bool            s_active;
bool            s_supports_float;
/* HF1: S_Init left because the 32-bit helper is still starting. */
static bool     s_backend_pending;
static unsigned s_backend_generation;   /* HF1 round 5: see S_BackendGeneration */
const sndapi_t  *s_api;

vec3_t      listener_origin;
vec3_t      listener_forward;
vec3_t      listener_right;
vec3_t      listener_up;
int         listener_entnum;

bool        s_registering;

int         s_paintedtime;  // sample PAIRS

// during registration it is possible to have more sounds
// than could actually be referenced during gameplay,
// because we don't want to free anything until we are
// sure we won't need it.
#define     MAX_SFX     (MAX_SOUNDS*2)
static sfx_t        known_sfx[MAX_SFX];
static int          num_sfx;

#define     MAX_PLAYSOUNDS  128
playsound_t s_playsounds[MAX_PLAYSOUNDS];
list_t      s_freeplays;
list_t      s_pendingplays;

/* Q2PRO-X: client-driven ambient loop list.  Populated by
 * S_AddAmbientLoop() each frame; consumed by both AL and DMA
 * backends inside their per-frame loop-sounds pass.  Cleared at
 * the top of S_Update so the previous frame's entries don't bleed
 * across.  Designed for AVFX (rain bed, wind, water murmur, etc.)
 * — kept tiny since real ambience needs only a handful of layers. */
ambient_loop_t s_ambient_loops[MAX_AMBIENT_LOOPS];
int            s_num_ambient_loops;

/* Q2PRO-X 2026-05-23 — see header note.  AVFX sets this to true
 * at the end of `CL_AVFX_UpdateAudio` every frame it actually
 * runs; backend stale-cleanup checks + clears it.  When AVFX does
 * NOT run (e.g. `SYNC_SLEEP_10` paint pass without CL_AddEntities),
 * the flag stays false and reserved ambient channels persist —
 * which is the desired behaviour for transient frame skips. */
bool           s_avfx_audio_ran_this_frame;

void S_NoteAvfxAudioRanThisFrame(void)
{
    s_avfx_audio_ran_this_frame = true;
}

cvar_t      *s_volume;
/* Q2PRO-X 2026-05-22 — runtime channel ceiling cvar.  See `sound.h` for
 * semantics.  Storage definition; declaration is `extern` in `sound.h`. */
cvar_t      *s_maxchannels;
int          s_maxchannels_requested_last;
int          s_voice_sources_reserved;
int          s_voice_sources_short;
/* HF1 round 6: voice chat was switched on in a session whose sound started
 * without the voice reserve; S_Update restarts sound once (see
 * S_VoiceChatSwitchedOn). */
static bool  s_voice_restart_wanted;
/* HF1 round 7 (PO): the OpenAL driver choice (al_provider) applies by itself:
 * a change asks for one restart, served in S_Update.  s_driver_attempted is
 * the choice the last start that tried OpenAL was made with (-1: none yet). */
static bool  s_driver_restart_wanted;
static int   s_driver_attempted = -1;
cvar_t      *s_ambient;
#if USE_DEBUG
cvar_t      *s_show;
#endif

/* Q2PRO-X: runtime gain multiplier [0..1] driven by screen.c via
 * S_SetRuntimeGain(). Checked by both al.c and dma.c in their
 * s_volume_changed callbacks — applied on top of s_volume without
 * touching the cvar. 1.0 = passthrough, 0.0 = muted. */
float       s_runtime_gain = 1.0f;

/* Q2PRO-X: demo-playback volume multiplier. When non-negative, the
 * sound mixer uses `s_volume * this value` for the master gain. The
 * `s_volume` cvar itself stays untouched, so the user's live-game
 * volume setting is never lost — not via config save, not via a
 * crash, not via alt+F4. Set by demo_player_overlay.c on demo start,
 * cleared on demo end; if either call is skipped (e.g. process
 * killed), the multiplier is just in-memory state and vanishes with
 * the process. */
float       s_volume_override = -1.0f;
cvar_t      *s_underwater;
cvar_t      *s_underwater_gain_hf;
cvar_t      *s_sampleformat;

static cvar_t   *s_enable;
static cvar_t   *s_auto_focus;

// Per-weapon volume cvars (default 50 = 1.0x gain).
static cvar_t   *s_weapon_vol[WSG_COUNT];

static const char *const s_weapon_cvar_names[WSG_COUNT] = {
    [WSG_NONE]            = "s_other_volume",
    [WSG_BLASTER]         = "s_weapon_blaster_volume",
    [WSG_SHOTGUN]         = "s_weapon_shotgun_volume",
    [WSG_SUPERSHOTGUN]    = "s_weapon_supershotgun_volume",
    [WSG_MACHINEGUN]      = "s_weapon_machinegun_volume",
    [WSG_CHAINGUN]        = "s_weapon_chaingun_volume",
    [WSG_HANDGRENADE]     = "s_weapon_handgrenade_volume",
    [WSG_GRENADELAUNCHER] = "s_weapon_grenadelauncher_volume",
    [WSG_ROCKETLAUNCHER]  = "s_weapon_rocketlauncher_volume",
    [WSG_HYPERBLASTER]    = "s_weapon_hyperblaster_volume",
    [WSG_RAILGUN]         = "s_weapon_railgun_volume",
    [WSG_BFG]             = "s_weapon_bfg_volume",
    [WSG_PLAYER]          = "s_player_volume",
    [WSG_AMBIENT]         = "s_ambient_volume",
    [WSG_PICKUP]          = "s_pickup_volume",
    [WSG_ENVIRONMENT]     = "s_environment_volume",
    [WSG_VOICE]           = "s_voice_volume",
    [WSG_MONSTER]         = "s_monster_volume",
    [WSG_ANNOUNCER]       = "s_announcer_volume",
    [WSG_INTERFACE]       = "s_interface_volume",
    [WSG_HITSOUND]        = "s_hitsound_volume",
};

float S_GetWeaponGain(weapon_sound_group_t group)
{
    if (group < WSG_NONE || group >= WSG_COUNT)
        return 1.0f;
    // Q2PRO-X 2026-06-07 — AVFX sounds (q2prox/avfx/*) carry their own
    // cl_avfx_audio_volume (+ per-sound cvars + the AVFX volume hub), so the
    // weapon/category gain must be transparent here.  Without this they fell
    // into WSG_NONE and were double-scaled by s_other_volume (PO bug report).
    if (group == WSG_AVFX)
        return 1.0f;
    // WSG_NONE (unclassified) uses s_other_volume if available
    if (group == WSG_NONE) {
        if (s_weapon_vol[WSG_NONE])
            return Q_clipf(s_weapon_vol[WSG_NONE]->value, 0.0f, 100.0f) / 50.0f;
        return 1.0f;
    }
    if (!s_weapon_vol[group])
        return 1.0f;
    return Q_clipf(s_weapon_vol[group]->value, 0.0f, 100.0f) / 50.0f;
}

// Conservative name-based fallback for secondary/loop sounds uniquely owned by a weapon.
weapon_sound_group_t S_ClassifyWeaponSound(const char *name)
{
    if (!name) return WSG_NONE;
    if (!Q_stricmp(name, "weapons/marker.wav") ||
        !Q_strncasecmp(name, "q2pro-x/hitsounds/", sizeof("q2pro-x/hitsounds/") - 1))
        return WSG_HITSOUND;
    // Q2PRO-X 2026-06-07 — all AVFX sounds live under q2prox/avfx/ and own
    // their volume via cl_avfx_audio_volume.  Classify them here so EVERY emit
    // path (one-shot S_IssuePlaysound + ambient loops in al.c/dma.c, both
    // backends) tags WSG_AVFX and skips s_other_volume / s_ambient_volume.
    if (Q_stristr(name, "q2prox/avfx/"))
        return WSG_AVFX;
    // Blaster projectile flight
    if (Q_stristr(name, "lasfly"))
        return WSG_BLASTER;
    // Hand grenades.  hgrena1b (pin pull) and hgrent1a (throw) arrive from
    // the server as plain svc_sound for the local player; without them here
    // the authoritative copy of a predicted cue fell into WSG_NONE and got
    // s_other_volume while the predicted copy got s_weapon_handgrenade_volume
    // — toggling cl_predict_hand_grenades changed the loudness of the same
    // event (gain-parity contract, research 2026-08-04 §2.7).
    if (Q_stristr(name, "hgrenc1b") || Q_stristr(name, "hgrenb1a") || Q_stristr(name, "hgrenb2a")
        || Q_stristr(name, "hgrena1b") || Q_stristr(name, "hgrent1a"))
        return WSG_HANDGRENADE;
    // Grenade launcher secondaries
    if (Q_stristr(name, "grenlb1b") || Q_stristr(name, "grenlx1a"))
        return WSG_GRENADELAUNCHER;
    // Rocket launcher secondaries
    if (Q_stristr(name, "rockfly") || Q_stristr(name, "rocklx1a"))
        return WSG_ROCKETLAUNCHER;
    // Hyperblaster secondaries
    if (Q_stristr(name, "hyprbu1a") || Q_stristr(name, "hyprbl1a") || Q_stristr(name, "hyprbd1a"))
        return WSG_HYPERBLASTER;
    // Chaingun spin-up/down/loop
    if (Q_stristr(name, "chngnu1a") || Q_stristr(name, "chngnl1a") || Q_stristr(name, "chngnd1a"))
        return WSG_CHAINGUN;
    // Railgun hum
    if (Q_stristr(name, "rg_hum"))
        return WSG_RAILGUN;
    // BFG secondaries
    if (Q_stristr(name, "bfg__l1a") || Q_stristr(name, "bfg__x1b") || Q_stristr(name, "bfg_hum"))
        return WSG_BFG;
    // Player movement sounds (jump, land, fall)
    if (Q_stristr(name, "jump1") || Q_stristr(name, "land1")
        || Q_stristr(name, "fall1") || Q_stristr(name, "fall2"))
        return WSG_PLAYER;
    // Footsteps
    if (Q_stristr(name, "player/step") || Q_stristr(name, "player/wade") ||
        (Q_stristr(name, "players/") && Q_stristr(name, "step")))
        return WSG_PLAYER;
    // Player voice — pain, death, taunts, idle
    // Sexed sounds: original name starts with * (e.g. *pain25_1)
    // Resolved name uses players/ (e.g. players/male/pain25_1)
    {
        bool is_voice = Q_stristr(name, "pain") || Q_stristr(name, "death") ||
            Q_stristr(name, "drown") || Q_stristr(name, "burn") ||
            Q_stristr(name, "gurp") || Q_stristr(name, "breath") ||
            Q_stristr(name, "gasp") || Q_stristr(name, "fry");
        if (is_voice && (name[0] == '*' || Q_stristr(name, "player/") || Q_stristr(name, "players/")))
            return WSG_VOICE;
    }
    // Item pickups — health, armor, ammo, weapons, keys, powerups
    if (Q_stristr(name, "items/") || Q_stristr(name, "pkup"))
        return WSG_PICKUP;
    // More pickups: armor/health/ammo specific
    if (Q_stristr(name, "misc/ar") || Q_stristr(name, "misc/power"))
        return WSG_PICKUP;
    // Environment — glass, doors, buttons, debris, platforms, switches
    if (Q_stristr(name, "world/") ||
        Q_stristr(name, "doors/") ||
        Q_stristr(name, "plats/") ||
        Q_stristr(name, "switches/"))
        return WSG_ENVIRONMENT;
    // More environment: misc breakable, sparks, water
    if (Q_stristr(name, "misc/spark") || Q_stristr(name, "misc/debris") ||
        Q_stristr(name, "misc/glass") || Q_stristr(name, "misc/comp") ||
        Q_stristr(name, "misc/tele"))
        return WSG_ENVIRONMENT;
    // Monster / enemy sounds — all sounds from monster directories
    if (Q_stristr(name, "berserk/") || Q_stristr(name, "boss3/") ||
        Q_stristr(name, "brain/") || Q_stristr(name, "chick/") ||
        Q_stristr(name, "flipper/") || Q_stristr(name, "float/") ||
        Q_stristr(name, "flyer/") || Q_stristr(name, "gladiator/") ||
        Q_stristr(name, "gunner/") || Q_stristr(name, "hover/") ||
        Q_stristr(name, "infantry/") || Q_stristr(name, "insane/") ||
        Q_stristr(name, "medic/") || Q_stristr(name, "mutant/") ||
        Q_stristr(name, "parasite/") || Q_stristr(name, "soldier/") ||
        Q_stristr(name, "supertank/") || Q_stristr(name, "tank/") ||
        Q_stristr(name, "boss2/") || Q_stristr(name, "makron/") ||
        Q_stristr(name, "jorg/") || Q_stristr(name, "stalker/") ||
        Q_stristr(name, "widow/") || Q_stristr(name, "daedalus/") ||
        Q_stristr(name, "carrier/") || Q_stristr(name, "gekk/") ||
        Q_stristr(name, "fixbot/") || Q_stristr(name, "guardian/") ||
        Q_stristr(name, "arachnid/") || Q_stristr(name, "shambler/"))
        return WSG_MONSTER;
    // Game announcer / computer — "computer updated", secret, etc.
    if (Q_stristr(name, "misc/talk") || Q_stristr(name, "misc/secret") ||
        Q_stristr(name, "misc/comp_up") || Q_stristr(name, "misc/pc_up"))
        return WSG_ANNOUNCER;
    // Water sounds — entering, exiting, wading, underwater
    if (Q_stristr(name, "watr_") || Q_stristr(name, "wade") ||
        Q_stristr(name, "h2ohit") || Q_stristr(name, "splash") ||
        Q_stristr(name, "water"))
        return WSG_ENVIRONMENT;
    // Menu / interface sounds
    if (Q_stristr(name, "misc/menu"))
        return WSG_INTERFACE;
    // Catch-all: anything under weapons/ not already classified is weapon-related
    if (Q_stristr(name, "weapons/"))
        return WSG_ENVIRONMENT;  // unclassified weapon-adjacent sounds → environment
    return WSG_NONE;
}

sampleformat_t S_GetSampleFormat(void)
{
    if (!s_sampleformat || !Q_stricmp(s_sampleformat->string, "auto"))
        return SFMT_AUTO;
    if (!Q_stricmp(s_sampleformat->string, "s16"))
        return SFMT_S16;
    if (!Q_stricmp(s_sampleformat->string, "float32"))
        return SFMT_FLOAT32;
    return SFMT_AUTO;
}

bool S_MenuSettingAvailable(const char *name)
{
    if (!name)
        return true;
    if (!strcmp(name, "s_mixahead") || !strcmp(name, "s_swapstereo") ||
        !strcmp(name, "s_resampler") || !strcmp(name, "s_driver"))
        return s_started == SS_DMA;
#if USE_OPENAL
    const bool al = s_started == SS_OAL;
    const bool native = al && QAL_Active()->kind != QAL_KIND_BRIDGE;
    if (!strcmp(name, "s_khz"))
        return s_started == SS_DMA || (native && !QAL_Active()->attrs_rejected);
    if (!strcmp(name, "s_sampleformat"))
        return s_started == SS_DMA || (al && S_SupportsFloat());
    if (!strcmp(name, "al_hrtf") || !strcmp(name, "al_binaural"))
        return native && qal_hrtf_ext;
    if (!strcmp(name, "al_binaural_encoding"))
        return native && (qal_output_mode_ext || qal_soft_config);
    if (!strcmp(name, "al_binaural_profile") || !strcmp(name, "al_binaural_hrtf_mode") ||
        !strcmp(name, "al_binaural_hrtf_size") || !strcmp(name, "al_binaural_crossfeed"))
        return native && qal_soft_config;
    if (!strcmp(name, "al_resampler") || !strcmp(name, "al_resampler_list"))
        return native && qal_source_resampler;
    if (!strcmp(name, "al_sound_profile") || !strncmp(name, "al_reverb", 9) ||
        !strncmp(name, "al_eax_", 7))
        return al && AL_MenuReverbAvailable(name);
    if (!strcmp(name, "al_profile"))
        return al;
    if (!strcmp(name, "s_underwater") || !strcmp(name, "s_underwater_gain_hf"))
        return s_started == SS_DMA || (al && AL_MenuUnderwaterAvailable());
    if (!strcmp(name, "s_auto_device"))
        return al && QAL_UsingDefaultDevice();
#else
    if (!strncmp(name, "al_", 3))
        return false;
#endif
    return true;
}

// =======================================================================
// Console functions
// =======================================================================

static void S_SoundInfo_f(void)
{
    /* Device-follow recovery lives above the backend and remains meaningful while
     * OpenAL/DMA is down.  Print it before the dead-backend return so a failed
     * rapid switch can be diagnosed instead of hiding the only useful state. */
    bool retry_armed = false;
    int retry_attempts = 0;
    S_GetDeviceFollowRetry(&retry_armed, &retry_attempts);
    cvar_t *auto_device = Cvar_FindVar("s_auto_device");
    Com_Printf("Default-device follow: %s; recovery=%s attempt=%d/%d\n",
               auto_device && auto_device->integer ? "enabled" : "disabled",
               retry_armed ? "armed" : "idle", retry_attempts,
               S_DEVICE_FOLLOW_MAX_RETRIES);
    if (!s_started) {
        Com_Printf("Sound system not started.\n");
        return;
    }

    s_api->sound_info();

    /* Q2PRO-X 2026-05-22 — channel ceiling diagnostic.  Print the
     * cvar setting (what the user asked for at next sound init),
     * the requested count at last init (what the user had configured
     * when sound came up), and the effective count (what the backend
     * actually allocated).  When the cvar setting != requested_last,
     * a `snd_restart` is needed to pick up the new value. */
    const int cvar_now  = s_maxchannels ? s_maxchannels->integer : 64;
    const int requested = s_maxchannels_requested_last;
    const int effective = s_numchannels;
    Com_Printf("Channel ceiling: cvar=%d requested_at_init=%d effective=%d (hard cap %d)\n",
               cvar_now, requested, effective, MAX_CHANNELS);
    if (effective < requested) {
        Com_Printf("  NOTE: driver limited the count below the requested value.\n");
    }
    if (s_voice_sources_reserved)
        Com_Printf("  Kept free for voice chat: %d sources.\n", s_voice_sources_reserved);
    if (s_voice_sources_short)
        Com_Printf("  Voice chat was off when sound started: no sources kept for it "
                   "(switching it on restarts sound once).\n");
    if (cvar_now != requested) {
        Com_Printf("  NOTE: cvar changed since init; `snd_restart` to apply %d.\n", cvar_now);
    }
}

/* =========================================================================
 * RETRACTION FIXTURE (snd_retract_fixture) - Codex round-2 B2.
 *
 * Exercises the REAL deferred-playsound seam: a queued cue must be gone
 * after S_StopChannelSound BEFORE the mixer issues it, an exact-sfx stop
 * must not touch a different sound on the same entity/channel, and the
 * hSfx = 0 form clears the whole scope.  S_Update() below is the real
 * pending-issue path, not a simulation.
 * ========================================================================= */
static int sndfx_asserted, sndfx_failed;

static void sndfx_check_(bool ok, const char *name)
{
    sndfx_asserted++;
    if (!ok) {
        sndfx_failed++;
        Com_Printf("SNDFIX FAIL: %s\n", name);
    } else {
        Com_Printf("SNDFIX ok: %s\n", name);
    }
}

static void S_RetractFixture_f(void)
{
    if (!s_started) {
        Com_Printf("SNDFIX: sound system not started\n");
        return;
    }
    sndfx_asserted = sndfx_failed = 0;

    const int ENT = 510;                 /* fixture-owned entity, unused range */
    qhandle_t a = S_RegisterSound("weapons/hgrena1b.wav");
    qhandle_t b = S_RegisterSound("weapons/hgrent1a.wav");
    int pend, act, pend2, act2;

    sndfx_check_(a && b, "precondition: both cues registered");

    /* --- a queued cue dies BEFORE the mixer can issue it --- */
    S_StopChannelSound(ENT, CHAN_WEAPON, 0);           /* clean slate */
    S_StartTaggedSound(NULL, ENT, CHAN_WEAPON, a, 1.0f, ATTN_NORM, 0,
                       WSG_HANDGRENADE);
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, a, &pend, &act);
    sndfx_check_(pend == 1 && act == 0,
                 "queue: the cue sits in the DEFERRED list, not on a channel");
    S_StopChannelSound(ENT, CHAN_WEAPON, a);
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, a, &pend, &act);
    sndfx_check_(pend == 0 && act == 0,
                 "retract: the deferred cue is gone before issue");
    S_Update();                                        /* the REAL issue path */
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, a, &pend, &act);
    sndfx_check_(pend == 0 && act == 0,
                 "issue pass: nothing resurrects after the real update");

    /* --- exact-sfx scope: the OTHER sound on the same entity/channel lives --- */
    S_StartTaggedSound(NULL, ENT, CHAN_WEAPON, a, 1.0f, ATTN_NORM, 0.25f,
                       WSG_HANDGRENADE);
    S_StartTaggedSound(NULL, ENT, CHAN_WEAPON, b, 1.0f, ATTN_NORM, 0.30f,
                       WSG_HANDGRENADE);
    S_StopChannelSound(ENT, CHAN_WEAPON, a);
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, a, &pend, &act);
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, b, &pend2, &act2);
    sndfx_check_(pend == 0 && act == 0,
                 "exact: the named cue is fully retracted");
    sndfx_check_(pend2 + act2 == 1,
                 "exact: the OTHER sound on the same entity/channel survives");

    /* --- hSfx = 0 clears the whole entity/channel scope --- */
    S_StartTaggedSound(NULL, ENT, CHAN_WEAPON, a, 1.0f, ATTN_NORM, 0.25f,
                       WSG_HANDGRENADE);
    S_StopChannelSound(ENT, CHAN_WEAPON, 0);
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, 0, &pend, &act);
    sndfx_check_(pend == 0 && act == 0,
                 "scope: hSfx=0 clears every deferred and issued match");
    S_Update();
    S_DebugCountChannelSound(ENT, CHAN_WEAPON, 0, &pend, &act);
    sndfx_check_(pend == 0 && act == 0,
                 "scope: still empty after the real update pass");

    Com_Printf("SNDFIX RESULT: %d asserted, %d failed\n",
               sndfx_asserted, sndfx_failed);
}

static void S_SoundList_f(void)
{
    int     i, count;
    sfx_t   *sfx;
    sfxcache_t  *sc;
    size_t  total;

    total = count = 0;
    for (sfx = known_sfx, i = 0; i < num_sfx; i++, sfx++) {
        if (!sfx->name[0])
            continue;
        sc = sfx->cache;
        if (sc) {
            total += sc->size;
            if (sc->loopstart >= 0)
                Com_Printf("L");
            else
                Com_Printf(" ");
            Com_Printf("(%2db) (%dch) %6i : %s\n", sc->width * 8, sc->channels, sc->size, sfx->name);
        } else {
            if (sfx->name[0] == '*')
                Com_Printf("  placeholder : %s\n", sfx->name);
            else
                Com_Printf("  not loaded  : %s (%s)\n",
                           sfx->name, Q_ErrorString(sfx->error));
        }
        count++;
    }
    Com_Printf("Total sounds: %d (out of %d slots)\n", count, num_sfx);
    Com_Printf("Total resident: %zu\n", total);
}

/* Q2PRO-X 2026-05-23 — list currently active channels (one-shots,
 * loop reservations, autosounds) with their sfx name and origin.
 * Designed for AVFX-audio debugging: spotting a wind/rain loop that
 * survived a profile change, or finding an entity sound that's
 * stuck looping.  Output groups: AVFX-reserved ambient channels,
 * one-shot channels with audible volume, autosounds. */
static const char *s_avfx_layer_name(int layer)
{
    switch (layer) {
    case AVFX_AMBIENT_NONE:           return "(none)";
    case AVFX_AMBIENT_RAIN:           return "rain";
    case AVFX_AMBIENT_HEAVY_RAIN:     return "heavy_rain";
    case AVFX_AMBIENT_UNDERWATER_RAIN:return "underwater_rain";
    case AVFX_AMBIENT_WIND:           return "wind";
    case AVFX_AMBIENT_SNOW_WIND:      return "snow_wind";
    case AVFX_AMBIENT_DUST_WIND:      return "dust_wind";
    case AVFX_AMBIENT_WATER_MURMUR:   return "water_murmur";
    case MENU_WEATHER_LAYER:          return "menu_weather";
    default:                          return "?";
    }
}

static void S_SoundActive_f(void)
{
    if (!s_started) {
        Com_Printf("Sound system not started.\n");
        return;
    }

    int reserved_count = 0;
    int active_count = 0;

    Com_Printf("Active channels (s_numchannels=%d):\n", s_numchannels);
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved) {
            const char *name = (ch->sfx && ch->sfx->name[0]) ? ch->sfx->name : "(none)";
            Com_Printf("  [%3d] AMBIENT layer=%-15s vol=%.2f sfx=%s\n",
                       i, s_avfx_layer_name(ch->ambient_layer),
                       (double)ch->master_vol, name);
            reserved_count++;
        } else if (ch->sfx && (ch->leftvol > 0.0f || ch->rightvol > 0.0f
                              || ch->autosound)) {
            Com_Printf("  [%3d] %-7s entnum=%-3d ent_ch=%-2d vol=%.2f L=%.2f R=%.2f sfx=%s\n",
                       i, ch->autosound ? "AUTO" : "ONESHOT",
                       ch->entnum, ch->entchannel,
                       (double)ch->master_vol,
                       (double)ch->leftvol, (double)ch->rightvol,
                       ch->sfx->name);
            active_count++;
        }
    }

    Com_Printf("Submitted AVFX ambient loops THIS frame "
               "(may show 0 after S_Update; reserved list above is more useful):\n");
    for (int i = 0; i < s_num_ambient_loops; i++) {
        const ambient_loop_t *al = &s_ambient_loops[i];
        const char *name = (al->sfx && al->sfx->name[0]) ? al->sfx->name : "(none)";
        Com_Printf("  layer=%-15s vol=%.2f sfx=%s\n",
                   s_avfx_layer_name(al->layer), (double)al->volume, name);
    }

    Com_Printf("Summary: reserved=%d active_oneshot=%d total_active=%d "
               "avfx_audio_ran_last=%d submitted_loops=%d\n",
               reserved_count, active_count,
               reserved_count + active_count,
               s_avfx_audio_ran_this_frame ? 1 : 0,
               s_num_ambient_loops);
}

/* HF1 local qualification: a deterministic, timed sound scene through the
 * real engine paths (registration/upload, local and positional one-shots
 * left/right/front/far, then the raw music stream with a 440 Hz tone).  It
 * runs only when started by `snd_hf1_scene` (session fixture, menu state):
 * the listener is placed at the origin facing +X for its duration. */
typedef struct {
    int         t_ms;
    const char  *sound;
    bool        local;
    vec3_t      origin;
} hf1_event_t;

static const hf1_event_t hf1_events[] = {
    {  300, "misc/talk.wav",        true,  {   0,    0, 0 } },
    { 1100, "weapons/rocklf1a.wav", false, {   0,  300, 0 } },   // left
    { 1900, "weapons/rocklf1a.wav", false, {   0, -300, 0 } },   // right
    { 2700, "weapons/rocklf1a.wav", false, { 300,    0, 0 } },   // front
    { 3500, "weapons/rocklf1a.wav", false, { 700,    0, 0 } },   // far
    { 4300, "items/pkup.wav",       true,  {   0,    0, 0 } },
};
#define HF1_STREAM_START_MS 5000
#define HF1_STREAM_END_MS   6500
#define HF1_SCENE_END_MS    7500

static struct {
    bool        active;
    unsigned    start;
    int         next;
    int64_t     stream_frames;
    double      phase;
    int         stream_batches;
    int         variant;        // 2: positional events in reverse order
} hf1_scene;

/* Qualification fixtures play tones and stall the main thread on purpose:
 * never from a config file, a server or RCON (Fable review B1). */
static bool S_HF1FixtureAllowed(void)
{
    if (!Cmd_FromConfigOrRemote())
        return true;
    Com_WPrintf("%s: qualification fixture, refused from a config file or a server\n", Cmd_Argv(0));
    return false;
}

static void S_HF1Scene_f(void)
{
    if (!S_HF1FixtureAllowed())
        return;
    if (!s_started) {
        Com_Printf("HF1SCENE: sound not started\n");
        return;
    }
    if (cls.state == ca_active) {
        Com_Printf("HF1SCENE: refused in a game (menu-state fixture)\n");
        return;
    }
    for (int i = 0; i < (int)q_countof(hf1_events); i++)
        S_RegisterSound(hf1_events[i].sound);
    memset(&hf1_scene, 0, sizeof(hf1_scene));
    hf1_scene.variant = Cmd_Argc() > 1 ? atoi(Cmd_Argv(1)) : 1;
    hf1_scene.active = true;
    hf1_scene.start = Sys_Milliseconds();
    VectorClear(listener_origin);
    VectorSet(listener_forward, 1, 0, 0);
    VectorSet(listener_right, 0, -1, 0);
    VectorSet(listener_up, 0, 0, 1);
    Com_Printf("HF1SCENE: start, backend %d, rate %d\n", (int)s_started, S_GetSampleRate());
}

static void S_HF1SceneTick(void)
{
    if (!hf1_scene.active)
        return;
    if (!s_started || cls.state == ca_active) {
        hf1_scene.active = false;
        return;
    }
    int t = (int)(Sys_Milliseconds() - hf1_scene.start);
    while (hf1_scene.next < (int)q_countof(hf1_events) && hf1_events[hf1_scene.next].t_ms <= t) {
        const hf1_event_t *e = &hf1_events[hf1_scene.next++];
        const hf1_event_t *pos = e;
        if (hf1_scene.variant == 2 && !e->local)
            pos = &hf1_events[1 + 4 - hf1_scene.next + 1];   // events 1..4 positions reversed
        qhandle_t h = S_RegisterSound(e->sound);
        if (e->local)
            S_StartLocalSound(e->sound);
        else
            S_StartSound(pos->origin, 0, CHAN_AUTO, h, 1.0f, ATTN_NORM, 0);
        Com_Printf("HF1SCENE: t=%d %s %s\n", t, e->local ? "local" : "positional", e->sound);
    }
    if (t >= HF1_STREAM_START_MS && t < HF1_STREAM_END_MS && s_api->need_raw_samples) {
        int rate = S_GetSampleRate() ? S_GetSampleRate() : 48000;
        int64_t due = (int64_t)(t - HF1_STREAM_START_MS + 200) * rate / 1000;
        int16_t pcm[2048 * 2];
        while (hf1_scene.stream_frames < due && s_api->need_raw_samples() > 0) {
            int n = 1024;
            for (int i = 0; i < n; i++) {
                int16_t v = (int16_t)(8000.0 * sin(hf1_scene.phase));
                hf1_scene.phase += 2.0 * 3.14159265358979323846 * 440.0 / rate;
                pcm[i * 2] = pcm[i * 2 + 1] = v;
            }
            hf1_scene.phase = fmod(hf1_scene.phase, 2.0 * 3.14159265358979323846);
            if (!s_api->raw_samples(n, rate, 2, 2, pcm, 1.0f))
                break;
            hf1_scene.stream_frames += n;
            hf1_scene.stream_batches++;
        }
    }
    if (t >= HF1_SCENE_END_MS) {
        hf1_scene.active = false;
        Com_Printf("HF1SCENE: done, %d stream batches, %lld stream frames\n",
                   hf1_scene.stream_batches, (long long)hf1_scene.stream_frames);
    }
}

/* HF1 qualification: a long music-stream run through the real raw path.
 * `snd_hf1_stream <seconds>`: 440 Hz kept ~200 ms ahead; at 40% a 2 s pause,
 * at 70% a drop (seek) after which the tone is 660 Hz - any 440 Hz after the
 * drop is old audio that survived it.  `silent` (D7, a real driver): the same
 * path with digital silence only. */
static struct {
    bool        active;
    unsigned    start, length_ms;
    double      phase, freq;
    int64_t     frames;
    bool        paused, dropped;
    unsigned    pause_until;
    bool        quit;           // `quit` argument: report and leave when done
    double      amp;            // 0 with `silent`
} hf1_stream;

static void S_HF1Stream_f(void)
{
    if (!S_HF1FixtureAllowed())
        return;
    if (!s_started || cls.state == ca_active) {
        Com_Printf("HF1STREAM: needs sound in the menu state\n");
        return;
    }
    memset(&hf1_stream, 0, sizeof(hf1_stream));
    hf1_stream.length_ms = (unsigned)(atof(Cmd_Argc() > 1 ? Cmd_Argv(1) : "300") * 1000.0);
    hf1_stream.freq = 440.0;
    hf1_stream.amp = 8000.0;
    for (int i = 2; i < Cmd_Argc(); i++) {
        if (!strcmp(Cmd_Argv(i), "quit"))
            hf1_stream.quit = true;
        else if (!strcmp(Cmd_Argv(i), "silent"))
            hf1_stream.amp = 0.0;
    }
    hf1_stream.start = Sys_Milliseconds();
    hf1_stream.active = true;
    Com_Printf("HF1STREAM: start, %u ms%s\n", hf1_stream.length_ms, hf1_stream.amp ? "" : ", digital silence");
}

static void S_HF1StreamTick(void)
{
    if (!hf1_stream.active)
        return;
    unsigned t = Sys_Milliseconds() - hf1_stream.start;
    if (!s_started || cls.state == ca_active || t >= hf1_stream.length_ms) {
        hf1_stream.active = false;
        Com_Printf("HF1STREAM: done at %u ms, %lld frames\n", t, (long long)hf1_stream.frames);
        if (hf1_stream.quit) {
            /* A long fixture outlives any `wait` in the launching script. */
            Cmd_ExecuteString(&cmd_buffer, "soundinfo");
            Cmd_ExecuteString(&cmd_buffer, "al_bridge_info");
            Com_Quit(NULL, ERR_DISCONNECT);
        }
        return;
    }
    if (!hf1_stream.paused && !hf1_stream.dropped && t >= hf1_stream.length_ms * 4 / 10) {
        hf1_stream.paused = true;
        hf1_stream.pause_until = t + 2000;
        S_PauseRawSamples(true);
        Com_Printf("HF1STREAM: pause at %u ms\n", t);
    }
    if (hf1_stream.paused && hf1_stream.pause_until && t >= hf1_stream.pause_until) {
        hf1_stream.pause_until = 0;
        S_PauseRawSamples(false);
        Com_Printf("HF1STREAM: resume at %u ms\n", t);
    }
    if (!hf1_stream.dropped && t >= hf1_stream.length_ms * 7 / 10) {
        hf1_stream.dropped = true;
        s_api->drop_raw_samples();
        hf1_stream.freq = 660.0;
        Com_Printf("HF1STREAM: drop at %u ms, now 660 Hz\n", t);
    }
    if (hf1_stream.pause_until)
        return;     // paused: keep the queue as it is
    int rate = S_GetSampleRate() ? S_GetSampleRate() : 48000;
    int16_t pcm[1024 * 2];
    while (s_api->have_raw_samples() < rate / 5 && s_api->need_raw_samples() > 0) {
        for (int i = 0; i < 1024; i++) {
            int16_t v = (int16_t)(hf1_stream.amp * sin(hf1_stream.phase));
            hf1_stream.phase += 2.0 * 3.14159265358979323846 * hf1_stream.freq / rate;
            pcm[i * 2] = pcm[i * 2 + 1] = v;
        }
        hf1_stream.phase = fmod(hf1_stream.phase, 2.0 * 3.14159265358979323846);
        if (!s_api->raw_samples(1024, rate, 2, 2, pcm, 1.0f))
            break;
        hf1_stream.frames += 1024;
    }
}

/* HF1 qualification: transport load.  `snd_hf1_load <n> <seconds>` keeps n
 * positional one-shots playing on a circle around the listener and moves
 * every one of them each sound update through the ordinary qalSource3f path,
 * as entity sounds do in a game, while the listener turns. */
static struct {
    bool        active;
    int         n;
    unsigned    start, length_ms;
    int         started;
    int64_t     moves;
    bool        quit;           // `quit`: report and leave when done
} hf1_load;

static void S_HF1Load_f(void)
{
    if (!S_HF1FixtureAllowed())
        return;
    if (!s_started || cls.state == ca_active) {
        Com_Printf("HF1LOAD: needs sound in the menu state\n");
        return;
    }
    memset(&hf1_load, 0, sizeof(hf1_load));
    hf1_load.n = Q_clip(atoi(Cmd_Argc() > 1 ? Cmd_Argv(1) : "64"), 1, 120);
    hf1_load.length_ms = (unsigned)(atof(Cmd_Argc() > 2 ? Cmd_Argv(2) : "20") * 1000.0);
    hf1_load.quit = Cmd_Argc() > 3 && !strcmp(Cmd_Argv(3), "quit");
    hf1_load.start = Sys_Milliseconds();
    hf1_load.active = true;
    S_RegisterSound("weapons/rocklf1a.wav");
    Com_Printf("HF1LOAD: %d sources for %u ms\n", hf1_load.n, hf1_load.length_ms);
}

static void S_HF1LoadTick(void)
{
    if (!hf1_load.active)
        return;
    unsigned t = Sys_Milliseconds() - hf1_load.start;
    if (!s_started || cls.state == ca_active || t >= hf1_load.length_ms) {
        hf1_load.active = false;
        S_StopAllSounds();
        Com_Printf("HF1LOAD: done, %d one-shots started, %lld source moves\n",
                   hf1_load.started, (long long)hf1_load.moves);
        if (hf1_load.quit) {
            Cmd_ExecuteString(&cmd_buffer, "soundinfo");
            Cmd_ExecuteString(&cmd_buffer, "al_bridge_info");
            Com_Quit(NULL, ERR_DISCONNECT);
        }
        return;
    }
    float yaw = t * 0.0009f;
    VectorSet(listener_forward, cosf(yaw), sinf(yaw), 0);
    VectorSet(listener_right, sinf(yaw), -cosf(yaw), 0);
    qhandle_t h = S_RegisterSound("weapons/rocklf1a.wav");
    sfx_t *sfx = S_SfxForHandle(h);
    int active = 0;
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->sfx != sfx || !ch->fixed_origin)
            continue;
        float a = (float)active * 6.2831853f / hf1_load.n + t * 0.0005f;
        VectorSet(ch->origin, 400 * cosf(a), 400 * sinf(a), 0);
#if USE_OPENAL
        if (s_started == SS_OAL)
            qalSource3f(ch->srcnum, AL_POSITION, -ch->origin[1], ch->origin[2], -ch->origin[0]);
#endif
        hf1_load.moves++;
        active++;
    }
    int pending = 0, issued = 0;
    S_DebugCountChannelSound(0, 0, h, &pending, &issued);
    for (int k = active + pending; k < hf1_load.n; k++) {
        vec3_t org = { 400.0f, 0.0f, 0.0f };
        S_StartSound(org, 0, CHAN_AUTO, h, 0.05f, ATTN_NORM, 0);
        hf1_load.started++;
    }
}

static void S_HF1Fade_f(void);

static const cmdreg_t c_sound[] = {
    { "stopsound", S_StopAllSounds },
    { "soundlist", S_SoundList_f },
    { "snd_retract_fixture", S_RetractFixture_f },
    { "soundinfo", S_SoundInfo_f },
    { "soundactive", S_SoundActive_f },

    { NULL }
};

/* Q2PRO-X 1.6 Final HF1 (Fable review round 2, B1R): the qualification
 * fixtures exist only in a process started with `+set snd_qualification 1`.
 * Nothing after start-up - config, console, alias, binding, server - can
 * make them appear. */
static void S_HF1Follow_f(void)
{
    if (Cmd_FromConfigOrRemote()) {
        Com_WPrintf("snd_hf1_follow: qualification fixture, refused from a config file or a server\n");
        return;
    }
#if USE_OPENAL
    AL_HF1FollowFixture();
#endif
}

static const cmdreg_t c_sound_hf1[] = {
    { "snd_hf1_follow", S_HF1Follow_f },
    { "snd_hf1_fade", S_HF1Fade_f },
    { "snd_hf1_stream", S_HF1Stream_f },
    { "snd_hf1_load", S_HF1Load_f },
    { "snd_hf1_scene", S_HF1Scene_f },

    { NULL }
};

bool S_QualificationFixtures(void)
{
    const char *v = Com_CommandLineSetValue("snd_qualification");
    return v && atoi(v) == 1;
}

/* =======================================================================
   Q2PRO-X 1.6 Final HF1 - "Servers cannot control sound"
   (s_server_control_lock, PO decision 2026-11-10).  While it is ON, nothing
   that comes from a game server - its stufftext, RCON into a listen server,
   a listen server's game module, or text any of them stored for later (an
   alias, a trigger, a key binding, cl_beginmapcmd / nextserver, an exec) -
   changes how sound is produced: engine, driver, device, output format and
   rate, channel count, the 32-bit helper's settings and actions, a restart.
   Volume, `play`, `stopsound` and music stay as they are.  The lock itself is
   never changed from those origins, whatever its value.
   ======================================================================= */

static cvar_t *s_server_control_lock;
static bool s_server_control_noticed;

/* Round 4 (Codex review B1): the policy does not depend on registration
 * order.  OpenAL settings are registered only when OpenAL starts, so a name
 * is recognised by its owner's prefix, never by flags alone:
 *   al_*   every OpenAL, EFX/EAX, HRTF/binaural and 32-bit helper setting;
 *   vc_*   every voice-chat setting (round 4, the microphone path);
 *   the s_* below, which select, restart or reshape the output.
 * Exempt by the PO's rule (volume, music, ordinary playback): s_volume,
 * s_ambient, s_underwater*, s_auto_focus, s_mute_when_inactive, the
 * per-weapon/player/ambient volumes, s_hitsound*, every ogg_*. */
static const char *const s_server_controlled_names[] = {
    "s_enable", "s_khz", "s_maxchannels", "s_sampleformat", "s_resampler", "s_driver",
    "s_mixahead", "s_swapstereo", "s_auto_device", "s_testsound", "s_show",
    "s_q2px_fade_thread", "snd_qualification",
};

static bool S_ServerControlLocked(void)
{
    cvar_t *v = s_server_control_lock ? s_server_control_lock : Cvar_FindVar("s_server_control_lock");
    return !v || v->integer != 0;   // not registered yet: the default, ON
}

static void S_ServerControlNotice(const char *what)
{
    if (s_server_control_noticed)
        return;
    s_server_control_noticed = true;
    Com_WPrintf("Sound: the server tried to change sound or voice chat (%s); ignored, because "
                "\"Servers cannot control sound\" is on (s_server_control_lock).\n", what);
}

void S_ServerControlNoticeReset(void)
{
    s_server_control_noticed = false;
}

static bool S_ServerControlledName(const char *name, int flags)
{
    if (flags & CVAR_SOUND)
        return true;
    if (!Q_strncasecmp(name, "al_", 3) || !Q_strncasecmp(name, "vc_", 3))
        return true;
    for (size_t i = 0; i < q_countof(s_server_controlled_names); i++)
        if (!Q_stricmp(name, s_server_controlled_names[i]))
            return true;
    return false;
}

bool CL_SoundCvarRejects(const char *name, int flags, from_t from)
{
    if (!name || !Cmd_OriginIsRemote(from))
        return false;
    if (Q_stricmp(name, "s_server_control_lock")) {
        if (!S_ServerControlledName(name, flags) || !S_ServerControlLocked())
            return false;
    }
    S_ServerControlNotice(name);
    return true;
}

/* Sound-control commands call this first: true = refused (one notice per
 * connection).  Only meaningful inside a command handler. */
bool S_ServerControlCommandRefused(void)
{
    if (!Cmd_FromRemote() || !S_ServerControlLocked())
        return false;
    S_ServerControlNotice(Cmd_Argv(0));
    return true;
}

// =======================================================================
// Init sound engine
// =======================================================================

static void s_auto_focus_changed(cvar_t *self)
{
    S_Activate();
}

/*
================
S_Init
================
*/
static void S_GainInfo_f(void)
{
    float master = s_volume ? Cvar_ClampValue(s_volume, 0, 1) : 0.0f;
    float ovr = s_volume_override;
    float eff = master * (ovr >= 0.0f ? Q_clipf(ovr, 0.0f, 1.0f) : 1.0f)
              * s_runtime_gain;
    Com_Printf("sound gain: s_volume=%.3f  demo multiplier=%s  runtime gain=%.3f"
               "  ->  effective=%.3f\n",
               master,
               ovr >= 0.0f ? va("%.3f", ovr) : "inactive (no demo)",
               s_runtime_gain, eff);
    Com_Printf("  started=%d  (runtime gain is the OLED idle fade and the "
               "app-inactive mute in screen.c)\n", (int)s_started);
}

/* HF1 round 8 (Codex r10 review P2; Fable's round-8 brief section 2): a sound
 * setting both carried CVAR_SOUND and had a change handler that queued its own
 * `snd_restart` (al.c AL_QueueRestart), so one change restarted sound twice
 * (s_enable, s_sampleformat, al_profile, al_resampler, al_hrtf, al_reverb,
 * al_binaural, al_binaural_encoding - measured, 1.6 Final too).  Both now ask
 * here; S_Update queues one `snd_restart` for both, and a start clears both. */
static bool s_restart_requested;

void S_RequestSoundRestart(void)
{
    s_restart_requested = true;
}

void S_Init(void)
{
    /* This start reads every sound setting: a restart asked for before it is
     * served by it (a manual snd_restart, the driver or voice restart, the
     * 32-bit helper's ready start). */
    cvar_modified &= ~CVAR_SOUND;
    s_restart_requested = false;

    Q2PX_MusicButtons_Reset();
    s_enable = Cvar_Get("s_enable", "2", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* PO 2026-07-10 — follow the OS default audio output live: when the system
     * default device changes (e.g. plug in headphones / switch to speakers),
     * auto snd_restart onto it without the user typing snd_restart.  ON by default;
     * OpenAL backend + default device only (a user-pinned al_device is left alone).
     * Registered BEFORE the s_enable early-return so it still archives / joins the
     * global config even when sound starts disabled (Codex review). */
    Cvar_Get("s_auto_device", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* HF1: "Servers cannot control sound", ON by default; registered before
     * every early return so it is saved and enforced with sound off too. */
    s_server_control_lock = Cvar_Get("s_server_control_lock", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* HF1: command-line-only qualification switch (fixture commands). */
    Cvar_GetCommandLineOnly("snd_qualification", "0", 0);
#if USE_OPENAL
    /* HF1: provider, device and 32-bit helper settings are global and must
     * exist with their final flags even while sound is off. */
    QAL_RegisterCvars();
#endif
    /* Owned automation can stay silent across game/config reloads without
     * rewriting the player's saved sound preference or touching OS volume. */
    const char *test_silent = getenv("Q2PROX_TEST_SILENT");
    if (test_silent && !strcmp(test_silent, "1")) {
        Com_Printf("Sound initialization disabled by process test environment.\n");
#if USE_OPENAL
        QALB_Stop();
#endif
        OGG_StartupIntroSoundUnavailable();
        return;
    }
    if (s_enable->integer <= SS_NOT) {
        Com_Printf("Sound initialization disabled.\n");
#if USE_OPENAL
        QALB_Stop();    // sound off never keeps the 32-bit helper
#endif
        OGG_StartupIntroSoundUnavailable();
        return;
    }

    Com_Printf("------- S_Init -------\n");

    s_volume = Cvar_Get("s_volume", "0.7", CVAR_ARCHIVE);
    /* HF1 round 5 (Defect 4): registered once.  S_Init runs again on every
     * sound restart - with the 32-bit helper at every start of the game - and
     * nothing removes the command, so a second registration printed
     * "Cmd_RegCommand: s_gain_info already defined" each time. */
    static bool s_gain_info_registered;
    if (!s_gain_info_registered) {
        Cmd_AddCommand("s_gain_info", S_GainInfo_f);
        s_gain_info_registered = true;
    }
    s_ambient = Cvar_Get("s_ambient", "1", 0);
    /* Q2PRO-X 2026-05-22 — sound channel ceiling.  Default 64 keeps
     * pre-2026-05-22 behaviour; user can raise up to MAX_CHANNELS
     * (currently 512) via menu / console.  Applied at sound init —
     * use `snd_restart` after changing to re-allocate.  Hard cap to
     * MAX_CHANNELS lives in `sound.h`. */
    s_maxchannels = Cvar_Get("s_maxchannels", "64", CVAR_ARCHIVE | CVAR_SOUND | CVAR_Q2PROXCFG_GLOBAL);
#if USE_DEBUG
    s_show = Cvar_Get("s_show", "0", 0);
#endif
    s_auto_focus = Cvar_Get("s_auto_focus", "0", 0);
    s_underwater = Cvar_Get("s_underwater", "1", 0);
    s_underwater_gain_hf = Cvar_Get("s_underwater_gain_hf", "0.25", 0);
    s_sampleformat = Cvar_Get("s_sampleformat", "auto", CVAR_SOUND | CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Pre-register DMA resampler cvar so it saves even when OpenAL is active
    Cvar_Get("s_resampler", "legacy", CVAR_ARCHIVE | CVAR_SOUND | CVAR_Q2PROXCFG_GLOBAL);

    // Per-weapon volume controls (default 50 = 1.0x gain, range 0..100).
    // Q2PRO-X 2026-05-17 Bugs/57 — loop now starts at i=0 (WSG_NONE) so
    // `s_other_volume` is registered as CVAR_Q2PROXCFG_GLOBAL just like
    // every other slot.  Previously it was skipped, so the menu's weak
    // Cvar_WeakGet created it without the flag and the "Прочее" slider
    // in the volumes menu didn't receive the `(G)` scope badge.  The
    // WSG_NONE callsite in S_GetWeaponGain still NULL-checks defensively.
    for (int i = 0; i < WSG_COUNT; i++) {
        if (s_weapon_cvar_names[i])
            s_weapon_vol[i] = Cvar_Get(s_weapon_cvar_names[i], "50", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    }

    // start one of available sound engines
    s_started = SS_NOT;
    s_backend_pending = false;
    s_voice_sources_reserved = 0;
    s_voice_sources_short = 0;
    s_voice_restart_wanted = false;     /* this start reads voice chat's state itself */
    s_driver_restart_wanted = false;    /* ... and the driver choice */

    /* HF1 D2: an explicit OpenAL provider (al_provider 1..3) that fails must
     * not rewrite the saved engine choice; Auto keeps the 1.6 Final rule. */
    bool keep_saved_engine = false;
    bool allow_software = true;
    (void)allow_software;

#if USE_OPENAL
    if (s_enable->integer < SS_OAL)
        QALB_Stop();    // the software engine never keeps the 32-bit helper

    if (s_started == SS_NOT && s_enable->integer >= SS_OAL) {
        s_driver_attempted = Q_clip(Cvar_VariableInteger("al_provider"), 0, 3);
        if (snd_openal.init()) {
            s_started = SS_OAL;
            s_api = &snd_openal;
        } else {
            keep_saved_engine = QAL_RequestIsExplicit();
            int why = QAL_LastResult();
            if (why == QAL_RESULT_PENDING) {
                /* The helper is starting off the main thread.  Leave without
                 * a fallback, without consuming the startup intro and without
                 * touching s_enable; QALB_Service queues the restart. */
                s_backend_pending = true;
                Com_Printf("----------------------\n");
                return;
            }
            if (why == QAL_RESULT_STOPPED)
                allow_software = false;     // 32-bit helper failed, fallback off
        }
    }
#endif

#if USE_SNDDMA
    if (s_started == SS_NOT && allow_software && s_enable->integer >= SS_DMA && snd_dma.init()) {
        s_started = SS_DMA;
        s_api = &snd_dma;
    }
#endif

    if (s_started == SS_NOT) {
        Com_EPrintf("Sound failed to initialize.\n");
        OGG_StartupIntroSoundUnavailable();
        goto fail;
    }

    Cmd_Register(c_sound);
    if (S_QualificationFixtures())
        Cmd_Register(c_sound_hf1);

    /* HF1 round 5: a new backend is up; producers of streamed sound re-choose
     * their output for it (S_BackendGeneration). */
    s_backend_generation++;

    // init playsound list
    // clear DMA buffer
    S_StopAllSounds();

    s_auto_focus->changed = s_auto_focus_changed;
    s_auto_focus_changed(s_auto_focus);

    num_sfx = 0;

    s_paintedtime = 0;

    s_registration_sequence = 1;
    menu_weather_bed[0] = 0;

    // start the cd track
    OGG_Play();

#if USE_OPENAL
    /* HF1 R8: voice owns OpenAL sources and a capture device; it rebuilds
     * them on every OpenAL start of a new backend generation. */
    if (s_started == SS_OAL)
        VC_SoundBackendUp();
#endif

fail:
    if (!keep_saved_engine)
        Cvar_SetInteger(s_enable, s_started, FROM_CODE);
    Com_Printf("----------------------\n");
}

bool S_BackendPending(void)
{
    return s_backend_pending;
}

unsigned S_BackendGeneration(void)
{
    return s_backend_generation;
}

/* HF1 round 6 (Fable round-5 review F1): the sound start keeps sources free
 * for voice chat only while voice chat is on, so a player with voice chat off
 * keeps every game channel the driver gives.  When voice chat is switched on
 * later on a driver that ran out of sources, sound restarts once and the new
 * start keeps the reserve; participants get their sources from the restart
 * (VC_SoundBackendUp).  Nothing happens on a driver with enough sources. */
void S_VoiceChatSwitchedOn(void)
{
#if USE_OPENAL
    if (s_started != SS_OAL || !s_voice_sources_short || s_voice_restart_wanted)
        return;
    Com_Printf("Voice chat switched on: restarting sound to keep sources free for voices.\n");
    s_voice_restart_wanted = true;
#endif
}

/* HF1 round 7 (PO 11.11: «при изменении в меню должен рестартиться звук, без
 * необходимости нажатия на куда то еще»): every change of the OpenAL driver
 * choice - any of the menu rows, the 32-bit switch, the console, a server
 * while "Servers cannot control sound" is off - asks for one sound restart.
 * Called from the al_provider change callback, which fires only for a real
 * change (an equal value, a config re-exec or a mod change fire nothing). */
void S_DriverChoiceChanged(void)
{
#if USE_OPENAL
    s_driver_restart_wanted = true;
#endif
}

#if USE_OPENAL
/* The trigger is the change; this only drops a restart that would start what
 * the last start already tried and got (A -> B -> A collapsed while a map was
 * loading).  A last start that did not give the chosen driver - it failed, or
 * 32-bit sound fell back to 64-bit - is tried again. */
static bool S_DriverChoiceNeedsRestart(int want)
{
    if (!s_enable || s_enable->integer < SS_OAL) {
        Com_Printf("Sound: OpenAL driver set to %s; it applies when the sound engine is OpenAL.\n",
                   QAL_ProviderName(want));
        return false;
    }
    if (want != s_driver_attempted)
        return true;
    if (s_backend_pending)
        return false;
    if (s_started != SS_OAL)
        return true;
    return QAL_Selection()->fallback_from_bridge;
}
#endif

/* Process exit: the 32-bit audio helper never outlives the client (its Job
 * Object would kill it anyway; this stops it in order). */
void S_ShutdownHelpers(void)
{
#if USE_OPENAL
    QALB_Stop();
#endif
}


// =======================================================================
// Shutdown sound engine
// =======================================================================

static void S_FreeSound(sfx_t *sfx)
{
    if (s_api->delete_sfx)
        s_api->delete_sfx(sfx);
    Z_Free(sfx->cache);
    Z_Free(sfx->truename);
    memset(sfx, 0, sizeof(*sfx));
}

void S_FreeAllSounds(void)
{
    int     i;
    sfx_t   *sfx;

    // free all sounds
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (!sfx->name[0])
            continue;
        S_FreeSound(sfx);
    }

    // A filesystem restart on a mod change frees every sample without
    // restarting the mixer. No queued loop or cached bed may outlive it.
    s_num_ambient_loops = 0;
    menu_weather_handle = 0;
    menu_weather_bed[0] = 0;
    num_sfx = 0;
}

/* Defined with the rest of the map-load fade further down.  Declared here
 * because S_Shutdown has to be the first thing that stops it. */
void S_Q2PX_MapLoadFadeThreadStop_(void);

void S_Shutdown(void)
{
    /* First, unconditionally, and before anything can touch the backend: the
     * fade worker holds a pointer straight into it.  `snd_restart` and the
     * WASAPI default-device follow both arrive here, so this one call covers
     * shutdown, restart and device handoff alike. */
    S_Q2PX_MapLoadFadeThreadStop_();

    /* Discard old hit areas, preserving the user's music mute. The replacement
     * backend belongs to the same client session and inherits that intent. */
    Q2PX_MusicButtons_Reset();

    if (!s_started)
        return;

    /* HF1 R8: before the backend goes away, voice deletes its participant
     * sources and closes capture; VC_SoundBackendUp rebuilds them. */
    VC_SoundBackendDown();

    S_StopAllSounds();
    S_FreeAllSounds();
    HealthAmbient_SoundShutdown();
    OGG_SoundBackendShutdown();

    s_api->shutdown();
    s_api = NULL;

    s_started = SS_NOT;
    s_active = false;
    s_supports_float = false;

    s_auto_focus->changed = NULL;

    Cmd_Deregister(c_sound);
    if (S_QualificationFixtures())
        Cmd_Deregister(c_sound_hf1);

    Z_LeakTest(TAG_SOUND);
}

void S_Activate(void)
{
    bool active;
    active_t level;

    if (!s_started)
        return;

    level = Cvar_ClampInteger(s_auto_focus, ACT_MINIMIZED, ACT_ACTIVATED);

    active = cls.active >= level;

    if (active == s_active)
        return;

    Com_DDDPrintf("%s: %d\n", __func__, active);
    s_active = active;

    s_api->activate();
}

/*
 * Q2PRO-X: set the runtime gain multiplier [0..1]. Applied on top of
 * s_volume without touching the cvar. 1.0 = full, 0.0 = muted.
 * Called from screen.c each frame — smooth OLED idle fade uses
 * intermediate values, app-inactive mute snaps to 0/1.
 */
void S_SetRuntimeGain(float gain)
{
    if (!s_started)
        return;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    if (s_runtime_gain == gain)
        return;
    s_runtime_gain = gain;
    /* Re-trigger the volume callback so the active backend re-applies
     * gain with the new multiplier taken into account. */
    if (s_volume && s_volume->changed)
        s_volume->changed(s_volume);
}

/*
 * Q2PRO-X: install a demo-playback volume multiplier. Pass a value
 * in [0..1] to scale `s_volume` during demo playback; pass a
 * negative number to clear it. Unlike a cvar-write scheme, this
 * never mutates `s_volume` and so can't leak into the user's saved
 * config if the process dies mid-demo.
 */
void S_SetVolumeOverride(float v)
{
    if (s_volume_override == v) return;   /* short-circuit */
    s_volume_override = v;
    if (s_started && s_volume && s_volume->changed)
        s_volume->changed(s_volume);
}

// =======================================================================
// Load a sound
// =======================================================================

/*
==================
S_SfxForHandle
==================
*/
sfx_t *S_SfxForHandle(qhandle_t hSfx)
{
    if (!hSfx) {
        return NULL;
    }

    Q_assert(hSfx > 0 && hSfx <= num_sfx);
    return &known_sfx[hSfx - 1];
}

static sfx_t *S_AllocSfx(void)
{
    sfx_t   *sfx;
    int     i;

    // find a free sfx
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (!sfx->name[0])
            break;
    }

    if (i == num_sfx) {
        if (num_sfx == MAX_SFX)
            return NULL;
        num_sfx++;
    }

    return sfx;
}

/*
==================
S_FindName

==================
*/
static sfx_t *S_FindName(const char *name, size_t namelen)
{
    int     i;
    sfx_t   *sfx;

    // see if already loaded
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (!FS_pathcmp(sfx->name, name)) {
            sfx->registration_sequence = s_registration_sequence;
            return sfx;
        }
    }

    // allocate new one
    sfx = S_AllocSfx();
    if (sfx) {
        memcpy(sfx->name, name, namelen + 1);
        sfx->registration_sequence = s_registration_sequence;
    }
    return sfx;
}

/*
=====================
S_BeginRegistration

=====================
*/
void S_BeginRegistration(void)
{
    s_registration_sequence++;
    menu_weather_bed[0] = 0;
    s_registering = true;
}

/*
==================
S_RegisterSound

==================
*/
qhandle_t S_RegisterSound(const char *name)
{
    char    buffer[MAX_QPATH];
    sfx_t   *sfx;
    size_t  len;

    if (!s_started)
        return 0;

    Q_assert(name);

    // empty names are legal, silently ignore them
    if (!*name)
        return 0;

    if (*name == '*') {
        len = Q_strlcpy(buffer, name, MAX_QPATH);
    } else if (*name == '#') {
        len = FS_NormalizePathBuffer(buffer, name + 1, MAX_QPATH);
    } else {
        len = Q_concat(buffer, MAX_QPATH, "sound/", name);
        if (len < MAX_QPATH)
            len = FS_NormalizePath(buffer);
    }

    // this MAY happen after prepending "sound/"
    if (len >= MAX_QPATH) {
        Com_DPrintf("%s: oversize name\n", __func__);
        return 0;
    }

    // normalized to empty name?
    if (len == 0) {
        Com_DPrintf("%s: empty name\n", __func__);
        return 0;
    }

    sfx = S_FindName(buffer, len);
    if (!sfx) {
        Com_DPrintf("%s: out of slots\n", __func__);
        return 0;
    }

    if (!s_registering) {
        S_LoadSound(sfx);
    }

    return (sfx - known_sfx) + 1;
}

/*
====================
S_RegisterSexedSound
====================
*/
static sfx_t *S_RegisterSexedSound(int entnum, const char *base)
{
    sfx_t           *sfx;
    const char      *model;
    char            buffer[MAX_QPATH];

    // determine what model the client is using.
    //
    // Q2PRO-X 2026-05-15 — mod-local skin override redirects the
    // `*<base>` sexed-sound source model for the local player or
    // for everyone else when active.  S_RegisterSexedSound is
    // called from the sfx playback path (`if (sfx->name[0] == '*')
    // ... S_RegisterSexedSound(entnum, sfx->name);`), so the
    // override flows into jump / pain / death wav resolution and
    // PO actually hears their chosen gender, not just sees the
    // chosen visual.  When the override is off or no cache resolves
    // for this slot, falls through to the legacy clientinfo lookup
    // (byte-equivalent to pre-feature behaviour).
    if (entnum > 0 && entnum <= MAX_CLIENTS) {
        extern const char *MSO_EffectiveModelName(int slot);
        const char *override_model = MSO_EffectiveModelName(entnum - 1);
        if (override_model && override_model[0])
            model = override_model;
        else
            model = cl.clientinfo[entnum - 1].model_name;
    } else {
        model = cl.baseclientinfo.model_name;
    }

    // if we can't figure it out, they're male
    if (!*model)
        model = "male";

    // see if we already know of the model specific sound
    if (Q_concat(buffer, MAX_QPATH, "players/", model, "/", base + 1) >= MAX_QPATH
        && Q_concat(buffer, MAX_QPATH, "players/", "male", "/", base + 1) >= MAX_QPATH)
        return NULL;

    sfx = S_FindName(buffer, FS_NormalizePath(buffer));

    // see if it exists
    if (sfx && !sfx->truename && !s_registering && !S_LoadSound(sfx)) {
        // no, revert to the male sound in the pak0.pak
        if (Q_concat(buffer, MAX_QPATH, "sound/player/male/", base + 1) < MAX_QPATH) {
            FS_NormalizePath(buffer);
            sfx->error = Q_ERR_SUCCESS;
            sfx->truename = S_CopyString(buffer);
        }
    }

    return sfx;
}

static void S_RegisterSexedSounds(void)
{
    int     sounds[MAX_SFX];
    int     i, j, total;
    sfx_t   *sfx;

    // find sexed sounds
    total = 0;
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (sfx->name[0] != '*')
            continue;
        if (sfx->registration_sequence != s_registration_sequence)
            continue;
        sounds[total++] = i;
    }

    // register sounds for baseclientinfo and other valid clientinfos
    for (i = 0; i <= MAX_CLIENTS; i++) {
        if (i > 0 && !cl.clientinfo[i - 1].model_name[0])
            continue;
        for (j = 0; j < total; j++) {
            sfx = &known_sfx[sounds[j]];
            S_RegisterSexedSound(i, sfx->name);
        }
    }
}

/*
=====================
S_EndRegistration

=====================
*/
void S_EndRegistration(void)
{
    int     i;
    sfx_t   *sfx;

    S_RegisterSexedSounds();

    // clear playsound list, so we don't free sfx still present there
    S_StopAllSounds();

    // free any sounds not from this registration sequence
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (!sfx->name[0])
            continue;
        if (sfx->registration_sequence != s_registration_sequence) {
            // don't need this sound
            S_FreeSound(sfx);
            continue;
        }
        // make sure it is paged in
        if (s_api->page_in_sfx)
            s_api->page_in_sfx(sfx);
    }

    // load everything in
    for (i = 0, sfx = known_sfx; i < num_sfx; i++, sfx++) {
        if (!sfx->name[0])
            continue;
        S_LoadSound(sfx);
    }

    s_registering = false;
}


//=============================================================================

/*
=================
S_PickChannel

picks a channel based on priorities, empty slots, number of channels
=================
*/
channel_t *S_PickChannel(int entnum, int entchannel)
{
    int         ch_idx;
    int         first_to_die;
    int         life_left;
    channel_t   *ch;

// Check for replacement sound, or find the best one to replace
    first_to_die = -1;
    life_left = INT_MAX;
    for (ch_idx = 0; ch_idx < s_numchannels; ch_idx++) {
        ch = &s_channels[ch_idx];
        /* Q2PRO-X 2026-05-01 — never let normal one-shots steal a
         * reserved AVFX ambient channel.  S_PickAmbientChannel()
         * passes through this guard by addressing channels by
         * `ambient_layer` directly.  Without this skip, normal
         * S_PickChannel(0, 0) was happily evicting ambient beds
         * (rain / wind / snow / etc.) as "shortest-life victims",
         * which produced the "wind only audible while paused"
         * regression PO reported. */
        if (ch->ambient_reserved)
            continue;
        // channel 0 never overrides unless out of channels
        if (ch->entnum == entnum && ch->entchannel == entchannel && entchannel != 0) {
            if (entchannel > 255 && ch->sfx)
                return NULL;    // channels >255 only allow single sfx on that channel
            // always override sound from same entity
            first_to_die = ch_idx;
            break;
        }

        // don't let monster sounds override player sounds
        if (ch->entnum == listener_entnum && entnum != listener_entnum && ch->sfx)
            continue;

        if (ch->end - s_paintedtime < life_left) {
            life_left = ch->end - s_paintedtime;
            first_to_die = ch_idx;
        }
    }

    if (first_to_die == -1)
        return NULL;

    ch = &s_channels[first_to_die];
    if (s_api->stop_channel)
        s_api->stop_channel(ch);
    memset(ch, 0, sizeof(*ch));

    return ch;
}

/*
=================
S_PickAmbientChannel

Q2PRO-X 2026-05-01 — find or allocate a stable channel slot for
an AVFX ambient layer.  Returns the existing reserved channel for
the layer if present (so refresh frames keep the same channel and
playback stays continuous), otherwise reserves a fresh channel
from the high end of `s_channels[]`.

Reservation policy: one slot per declared ambient layer is taken from the
high end, and only when at least sixteen gameplay channels remain. Below that
budget we don't reserve at all and the caller falls back to no
ambient (silent OK).  This keeps the gameplay channel pool
intact for weapons / players on small backends.
=================
*/
channel_t *S_PickAmbientChannel(int layer)
{
    if (layer == AVFX_AMBIENT_NONE)
        return NULL;
    if (layer != MENU_WEATHER_LAYER && s_numchannels < AVFX_AMBIENT_MIN_CHANNELS)
        return NULL;

    /* First pass — find an existing reservation for this layer
     * so the channel stays continuous across refresh frames. */
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved && ch->ambient_layer == layer)
            return ch;
    }

    // The menu borrows a normal voice only while audible.
    if (layer == MENU_WEATHER_LAYER)
        return S_PickChannel(-1, 0);

    /* Second pass — reserve from the high end (one slot per enum layer).
     * Pick the first free reserved-eligible slot (no sfx).  If
     * all reserved slots are taken by other layers, allow
     * stealing the LRU one (oldest end-time). */
    int reserved_start = s_numchannels - AVFX_AMBIENT_RESERVED_CHANNELS;
    if (reserved_start < 0) reserved_start = 0;
    int free_idx = -1;
    int oldest_idx = -1;
    int oldest_end = INT_MAX;
    for (int i = reserved_start; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (!ch->ambient_reserved && !ch->sfx) {
            free_idx = i;
            break;
        }
        if (ch->ambient_reserved) {
            if (ch->end < oldest_end) {
                oldest_end = ch->end;
                oldest_idx = i;
            }
        }
    }

    int pick = (free_idx >= 0) ? free_idx : oldest_idx;
    if (pick < 0)
        return NULL;

    channel_t *ch = &s_channels[pick];
    if (s_api->stop_channel)
        s_api->stop_channel(ch);
    memset(ch, 0, sizeof(*ch));
    ch->ambient_reserved = true;
    ch->ambient_layer    = layer;
    return ch;
}

/*
=================
S_AllocPlaysound
=================
*/
static playsound_t *S_AllocPlaysound(void)
{
    playsound_t *ps = PS_FIRST(&s_freeplays);

    if (PS_TERM(ps, &s_freeplays))
        return NULL;        // no free playsounds

    // unlink from freelist
    List_Remove(&ps->entry);

    return ps;
}

/*
=================
S_FreePlaysound
=================
*/
static void S_FreePlaysound(playsound_t *ps)
{
    // unlink from channel
    List_Remove(&ps->entry);

    // add to free list
    List_Insert(&s_freeplays, &ps->entry);
}

/*
===============
S_IssuePlaysound

Take the next playsound and begin it on the channel
This is never called directly by S_Play*, but only
by the update loop.
===============
*/
void S_IssuePlaysound(playsound_t *ps)
{
    channel_t   *ch;
    sfxcache_t  *sc;

#if USE_DEBUG
    if (s_show->integer)
        Com_Printf("Issue %i\n", ps->begin);
#endif
    // pick a channel to play on
    ch = S_PickChannel(ps->entnum, ps->entchannel);
    if (!ch) {
        S_FreePlaysound(ps);
        return;
    }

    sc = S_LoadSound(ps->sfx);
    if (!sc) {
        Com_Printf("S_IssuePlaysound: couldn't load %s\n", ps->sfx->name);
        S_FreePlaysound(ps);
        return;
    }

    // spatialize
    if (ps->attenuation == ATTN_STATIC)
        ch->dist_mult = ps->attenuation * 0.001f;
    else
        ch->dist_mult = ps->attenuation * 0.0005f;
#if USE_OPENAL
    // r1q2-like reference distance: 240/attenuation wu (ATTN_NORM=240, IDLE=120, STATIC=80)
    ch->al_refdist = (ps->attenuation > 0.0f) ? 240.0f / ps->attenuation : 8192.0f;
#endif
    // Apply per-weapon volume: explicit tag first, then fallback by name.
    {
        weapon_sound_group_t wg = ps->weapon_group;
        if (wg == WSG_NONE && ps->sfx)
            wg = S_ClassifyWeaponSound(ps->sfx->name);
        ch->weapon_group = wg;
        ch->master_vol = ps->volume * S_GetWeaponGain(wg);
    }
    ch->entnum = ps->entnum;
    ch->entchannel = ps->entchannel;
    ch->sfx = ps->sfx;
    VectorCopy(ps->origin, ch->origin);
    ch->fixed_origin = ps->fixed_origin;
    ch->pos = 0;
    ch->end = s_paintedtime + sc->length;

    {
        static cvar_t *s_dbg;
        if (!s_dbg) s_dbg = Cvar_FindVar("cl_predict_debug");
        if (s_dbg && s_dbg->integer >= 2
            && ps->entnum == listener_entnum && ps->entchannel != CHAN_VOICE) {
            Com_Printf("SND.issue: ch=%d sfx=[%s] atten=%.2f vol=%.1f fixed=%d t=%u\n",
                       ps->entchannel, ps->sfx->name,
                       ps->attenuation, ps->volume,
                       (int)ps->fixed_origin, cls.realtime);
        }
    }

    s_api->play_channel(ch);
    RocketDiag_Log("SOUND_ISSUED", "queue=%p channel=%d sfx=%s ent=%d entchannel=%d fixed=%d pos=%.3f,%.3f,%.3f begin=%u api=%d",
        (void *)ps, (int)(ch-s_channels), ps->sfx->name, ps->entnum, ps->entchannel,
        ps->fixed_origin, ROCKET_DIAG_XYZ(ch->origin), ps->begin, s_started);

    // free the playsound
    S_FreePlaysound(ps);
}

// =======================================================================
// Start a sound effect
// =======================================================================

/*
====================
S_StartSound

Validates the params and queues the sound up
if pos is NULL, the sound will be dynamically sourced from the entity
Entchannel 0 will never override a playing sound
====================
*/
void S_StartTaggedSound(const vec3_t origin, int entnum, int entchannel, qhandle_t hSfx, float vol, float attenuation, float timeofs, weapon_sound_group_t weapon_group)
{
    sfxcache_t  *sc;
    playsound_t *ps, *sort;
    sfx_t       *sfx;

    if (!s_started)
        return;
    if (!s_active)
        return;
    if (!(sfx = S_SfxForHandle(hSfx)))
        return;

    if (sfx->name[0] == '*') {
        sfx = S_RegisterSexedSound(entnum, sfx->name);
        if (!sfx)
            return;
    }

    // make sure the sound is loaded
    sc = S_LoadSound(sfx);
    if (!sc)
        return;     // couldn't load the sound's data

    // make the playsound_t
    ps = S_AllocPlaysound();
    if (!ps)
        return;

    if (origin) {
        VectorCopy(origin, ps->origin);
        ps->fixed_origin = true;
    } else {
        ps->fixed_origin = false;
    }

    ps->entnum = entnum;
    ps->entchannel = entchannel;
    ps->attenuation = attenuation;
    ps->volume = vol;
    ps->sfx = sfx;
    ps->weapon_group = weapon_group;
    ps->begin = s_api->get_begin_ofs(timeofs);
    RocketDiag_Log("SOUND_QUEUED", "queue=%p handle=%d sfx=%s ent=%d entchannel=%d fixed=%d pos=%.3f,%.3f,%.3f vol=%.3f att=%.3f offset=%.3f begin=%u",
        (void *)ps, hSfx, sfx->name, entnum, entchannel, !!origin,
        origin ? origin[0] : 0, origin ? origin[1] : 0, origin ? origin[2] : 0,
        vol, attenuation, timeofs, ps->begin);

    // sort into the pending sound list
    LIST_FOR_EACH(playsound_t, sort, &s_pendingplays, entry)
        if (sort->begin >= ps->begin)
            break;

    List_Append(&sort->entry, &ps->entry);
}

void S_StartSound(const vec3_t origin, int entnum, int entchannel, qhandle_t hSfx, float vol, float attenuation, float timeofs)
{
    S_StartTaggedSound(origin, entnum, entchannel, hSfx, vol, attenuation, timeofs, WSG_NONE);
}

void S_StopEntitySounds(int entnum)
{
    if (!s_started || entnum <= 0)
        return;

    /* A deferred playsound must be removed as well as an already issued
     * channel, otherwise a stop in the same frame can still start it later. */
    playsound_t *ps, *next;
    LIST_FOR_EACH_SAFE(playsound_t, ps, next, &s_pendingplays, entry) {
        if (ps->entnum == entnum)
            S_FreePlaysound(ps);
    }
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (!ch->ambient_reserved && ch->sfx && ch->entnum == entnum) {
            if (s_api->stop_channel)
                s_api->stop_channel(ch);
            memset(ch, 0, sizeof(*ch));
        }
    }
}

/* Stop the channels of one entity+entchannel that are still playing a
 * SPECIFIC sound.  A falsified prediction must be able to RETRACT its own cue
 * (the hand-grenade countdown) without touching whatever else the entity is
 * playing; passing hSfx = 0 stops the entity channel regardless of sound. */
void S_StopChannelSound(int entnum, int entchannel, qhandle_t hSfx)
{
    if (!s_started)
        return;
    const sfx_t *sfx = hSfx ? S_SfxForHandle(hSfx) : NULL;

    /* A DEFERRED playsound is part of the cue too: a retraction that only
     * silenced issued channels reported the cue as stopped while a queued
     * copy (timeofs) started later anyway (Codex round-2 B2).  Mirror
     * S_StopEntitySounds: purge the pending list first, with the exact
     * entity/channel/sfx scope. */
    playsound_t *ps, *next;
    LIST_FOR_EACH_SAFE(playsound_t, ps, next, &s_pendingplays, entry) {
        if (ps->entnum != entnum || ps->entchannel != entchannel)
            continue;
        if (sfx && ps->sfx != sfx)
            continue;
        S_FreePlaysound(ps);
    }

    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved || !ch->sfx)
            continue;
        if (ch->entnum != entnum || ch->entchannel != entchannel)
            continue;
        if (sfx && ch->sfx != sfx)
            continue;
        if (s_api->stop_channel)
            s_api->stop_channel(ch);
        memset(ch, 0, sizeof(*ch));
    }
}

/* Diagnostic census for the retraction fixtures: how many DEFERRED playsounds
 * and how many issued channels currently match the scope.  hSfx = 0 counts
 * the whole entity/channel scope. */
void S_DebugCountChannelSound(int entnum, int entchannel, qhandle_t hSfx,
                              int *pending, int *active)
{
    *pending = *active = 0;
    if (!s_started)
        return;
    const sfx_t *sfx = hSfx ? S_SfxForHandle(hSfx) : NULL;
    playsound_t *ps;
    LIST_FOR_EACH(playsound_t, ps, &s_pendingplays, entry) {
        if (ps->entnum != entnum || ps->entchannel != entchannel)
            continue;
        if (sfx && ps->sfx != sfx)
            continue;
        (*pending)++;
    }
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved || !ch->sfx)
            continue;
        if (ch->entnum != entnum || ch->entchannel != entchannel)
            continue;
        if (sfx && ch->sfx != sfx)
            continue;
        (*active)++;
    }
}

void S_ParseStartSound(void)
{
    qhandle_t handle = cl.sound_precache[snd.index];

    if (!handle)
        return;

#if USE_DEBUG
    if (developer->integer && !(snd.flags & SND_POS))
        CL_CheckEntityPresent(snd.entity, "sound");
#endif

    S_StartSound((snd.flags & SND_POS) ? snd.pos : NULL,
                 snd.entity, snd.channel, handle,
                 snd.volume, snd.attenuation, snd.timeofs);
}

/*
==================
S_StartLocalSound
==================
*/
void S_StartLocalSound(const char *sound)
{
    if (s_started) {
        qhandle_t sfx = S_RegisterSound(sound);
        S_StartSound(NULL, listener_entnum, 0, sfx, 1, ATTN_NONE, 0);
    }
}

void S_StartLocalSoundOnce(const char *sound)
{
    if (s_started) {
        qhandle_t sfx = S_RegisterSound(sound);
        S_StartSound(NULL, listener_entnum, 256, sfx, 1, ATTN_NONE, 0);
    }
}

/* Q2PRO-X: public API — add a listener-relative ambient loop for
 * this frame.  Backend consumes the accumulated list during S_Update.
 * Duplicate sfx merge by max volume so callers can layer multiple
 * conditions without overlap.  Silently no-ops on missing sound
 * system or invalid sfx handle.
 *
 * Note on handle vs asset: a non-zero S_RegisterSound handle means
 * a name slot was allocated, NOT that the WAV file was found.
 * Uncached sfx (sfx->cache == NULL — e.g. file missing or load
 * failed) are skipped by the AL/DMA loop submission paths so
 * missing-asset behaviour is silent-OK per TZ §4.6 audio rules. */
static void S_AddAmbientLoopInternal_(qhandle_t sfx_handle, float vol, int layer,
                                      const vec3_t origin, float attenuation)
{
    if (!s_started)
        return;
    if (sfx_handle <= 0)
        return;
    if (vol <= 0.0f)
        return;

    sfx_t *sfx = S_SfxForHandle(sfx_handle);
    if (!sfx)
        return;

    if (vol > 1.0f)
        vol = 1.0f;

    /* Q2PRO-X 2026-05-01 — dedupe by LAYER first when caller
     * supplied a non-zero layer, fall back to sfx-handle dedupe
     * for legacy untagged callers.  Layer-based dedupe is what
     * makes "rain or heavy_rain" cleanly mutually exclusive — the
     * rain layer is a single slot regardless of which sample is
     * loaded into it. */
    if (layer != AVFX_AMBIENT_NONE) {
        for (int i = 0; i < s_num_ambient_loops; i++) {
            if (s_ambient_loops[i].layer == layer) {
                s_ambient_loops[i].sfx    = sfx;
                if (vol > s_ambient_loops[i].volume)
                    s_ambient_loops[i].volume = vol;
                s_ambient_loops[i].positional = origin != NULL;
                s_ambient_loops[i].attenuation = origin ? attenuation : ATTN_NONE;
                if (origin)
                    VectorCopy(origin, s_ambient_loops[i].origin);
                return;
            }
        }
    } else {
        for (int i = 0; i < s_num_ambient_loops; i++) {
            if (s_ambient_loops[i].sfx == sfx
             && s_ambient_loops[i].layer == AVFX_AMBIENT_NONE) {
                if (vol > s_ambient_loops[i].volume)
                    s_ambient_loops[i].volume = vol;
                return;
            }
        }
    }

    if (s_num_ambient_loops >= MAX_AMBIENT_LOOPS)
        return;

    s_ambient_loops[s_num_ambient_loops].sfx    = sfx;
    s_ambient_loops[s_num_ambient_loops].volume = vol;
    s_ambient_loops[s_num_ambient_loops].layer  = layer;
    s_ambient_loops[s_num_ambient_loops].positional = origin != NULL;
    s_ambient_loops[s_num_ambient_loops].attenuation = origin ? attenuation : ATTN_NONE;
    if (origin)
        VectorCopy(origin, s_ambient_loops[s_num_ambient_loops].origin);
    s_num_ambient_loops++;
}

void S_AddAmbientLoop(qhandle_t sfx_handle, float vol, int layer)
{
    S_AddAmbientLoopInternal_(sfx_handle, vol, layer, NULL, ATTN_NONE);
}

void S_AddAmbientLoopAt(qhandle_t sfx_handle, float vol, int layer,
                        const vec3_t origin, float attenuation)
{
    if (!origin || !isfinite(origin[0]) || !isfinite(origin[1]) || !isfinite(origin[2]))
        return;
    if (!isfinite(attenuation) || attenuation <= 0.0f)
        return;
    S_AddAmbientLoopInternal_(sfx_handle, vol, layer, origin, attenuation);
}

/* Q2PRO-X 2026-05-01 — explicit ambient shutdown.  Stops every
 * reserved ambient channel right now, regardless of layer.  The
 * normal "stop one layer" flow goes through the stale-cleanup
 * pass in AL/DMA AddAmbientLoops(); this helper is for the
 * "AVFX master toggle off → kill all beds immediately" case
 * which the stale-cleanup gate would miss (it's gated on having
 * at least one loop submitted that frame). */
void S_StopAllAmbientLoops(void)
{
    if (!s_started)
        return;
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (!ch->ambient_reserved || ch->ambient_layer == MENU_WEATHER_LAYER)
            continue;
        if (s_api->stop_channel)
            s_api->stop_channel(ch);
        memset(ch, 0, sizeof(*ch));
    }
}

enum { MENU_THUNDER_CHANNEL = 513 };

void S_MenuWeatherLoop(const char *bed, float gain)
{
    if (strcmp(menu_weather_bed, bed)) {
        menu_weather_handle = S_RegisterSound(va("q2prox/avfx/%s.wav", bed));
        Q_strlcpy(menu_weather_bed, bed, sizeof(menu_weather_bed));
    }
    S_AddAmbientLoop(menu_weather_handle, gain, MENU_WEATHER_LAYER);
}

void S_MenuThunder(qhandle_t sound, float gain)
{
    S_StartTaggedSound(NULL, -1, MENU_THUNDER_CHANNEL, sound, gain, ATTN_NONE, 0, WSG_INTERFACE);
}

void S_StopMenuWeather(void)
{
    if (!s_started) return;
    S_StopChannelSound(-1, MENU_THUNDER_CHANNEL, 0);
    for (int i = 0; i < s_numchannels; i++) {
        channel_t *ch = &s_channels[i];
        if (ch->ambient_reserved && ch->ambient_layer == MENU_WEATHER_LAYER) {
            if (s_api->stop_channel) s_api->stop_channel(ch);
            memset(ch, 0, sizeof(*ch));
        }
    }
}

/*
==================
S_StopAllSounds
==================
*/
void S_StopAllSounds(void)
{
    int     i;

    if (!s_started)
        return;

    // clear all the playsounds
    memset(s_playsounds, 0, sizeof(s_playsounds));

    List_Init(&s_freeplays);
    List_Init(&s_pendingplays);

    for (i = 0; i < MAX_PLAYSOUNDS; i++)
        List_Append(&s_freeplays, &s_playsounds[i].entry);

    s_api->stop_all_sounds();

    // clear all the channels
    memset(s_channels, 0, sizeof(s_channels));
}

/* ==========================================================================
 * Q2PRO-X 1.5 — map-load music fade
 * ==========================================================================
 *
 * Loading a map used to cut the startup Intro and the online player dead.  This
 * is one shared ramp that both raw-stream gain points multiply by, so the music
 * loses its volume over a couple of seconds instead of vanishing between two
 * frames.
 *
 * It deliberately touches no cvar.  `ogg_volume`, `cl_music_online_volume` and
 * `s_volume` are read exactly as before and keep their values; this is a
 * multiplier applied on the way to the mixer, and nothing outside these three
 * functions can observe it.
 *
 * The clock is the system clock rather than the client frame counter, because a
 * map load is precisely when frames stop being regular. */
#define S_Q2PX_MAPLOAD_FADE_MS 3000u
/* How long silence is held after the ramp so the intro finisher and the
 * online autopause can see it.  Both poll every frame; after this the fade
 * releases itself, because a gain left at zero would mute the next track
 * for the whole map. */
#define S_Q2PX_MAPLOAD_FADE_HOLD_MS 300u
/* Who this fade was started for.  A completion is held until one of them
 * acknowledges it; it is abandoned only when NONE of them still exists, because
 * then no acknowledgement can ever arrive.  Time has nothing to do with it: a
 * two-second stopwatch in the tick used to reset DONE from inside the very
 * loading loops that were supposed to be waiting for it. */
#define Q2PX_FADE_OWNER_INTRO   BIT(0)  /* the startup intro is presenting   */
#define Q2PX_FADE_OWNER_OGG     BIT(1)  /* ordinary music, about to switch   */
#define Q2PX_FADE_OWNER_ONLINE  BIT(2)  /* the online player, to be paused   */
#define Q2PX_FADE_OWNER_TEST    BIT(3)  /* the fixture, always alive         */

/* The fade is a small state machine with a DURABLE completion, because the
 * whole point of it is to survive a client that stops running frames for over
 * a second.  A getter that released the fade meant the completion could be
 * erased by the first poll after the stall - see S_Q2PX_MapLoadFadeApply. */
typedef enum {
    Q2PX_FADE_IDLE = 0,     /* nothing fading; gain is 1                     */
    Q2PX_FADE_RUNNING,      /* the ramp is descending                        */
    Q2PX_FADE_DONE,         /* silent, and LATCHED until a consumer acks it  */
} q2px_fade_phase_t;

static q2px_fade_phase_t s_q2px_fade_phase;
static unsigned s_q2px_fade_owners;     /* recorded at Begin                */
static bool S_Q2PX_MapLoadFadeOwnerAlive_(void);
static unsigned s_q2px_fade_done_at;    /* when DONE was latched, for logs  */
static unsigned s_q2px_fade_stale_releases;
static unsigned s_q2px_mapload_fade_start;

/* The ramp runs on its own thread, because the thing it has to survive is
 * a driver call that blocks the whole client for nearly two seconds. */
/* Everything the worker is allowed to know.  Written once before the thread
 * starts and read only by the thread after that, so there is no shared mutable
 * state between them at all - not the backend pointer, not s_started, not the
 * fade clock.  That, plus joining before teardown, is the whole ownership
 * scheme; there is nothing left for a mutex to protect on this side. */
typedef struct {
    void        (*set_gain)(float);
    unsigned    start_ms;
    unsigned    duration_ms;
} s_q2px_fade_job_t;

static pthread_t            s_q2px_fade_thread;
static atomic_bool          s_q2px_fade_thread_run;
static bool                 s_q2px_fade_thread_live;
static s_q2px_fade_job_t    s_q2px_fade_job;
/* Reported by the main thread, written by the worker. */
static _Atomic float        s_q2px_fade_worst_step;
/* HANG DIAG: where the worker is, read by the main thread before it joins.
 * 0 idle, 1 about to write the gain, 2 written, 3 sleeping. */
static atomic_int           s_q2px_fade_worker_phase;

static bool     s_q2px_mapload_fade_reported;
/* How many sample batches actually reached the mixer at a reduced gain.  This
 * is the difference between "the music faded" and "a timer ran while the music
 * was already cut": a hard stop submits nothing, so this stays at zero. */
static unsigned s_q2px_mapload_fade_batches;

/* The batch count alone was proxy evidence: it says samples were HANDED to the
 * mixer, not that anything was heard.  If the client stops pumping audio while
 * it loads, the queued tail runs dry and the player hears a cut no matter what
 * the gain was doing.  The gap between submissions is what actually decides
 * whether the fade is audible. */
static unsigned s_q2px_mapload_fade_last_ms;
static unsigned s_q2px_mapload_fade_worst_gap;
/* Milliseconds of audio actually handed to the mixer since the fade began.
 * This, and not the clock, is what the ramp follows. */
static unsigned s_q2px_mapload_fade_delivered_ms;
/* If the pump never comes back, the fade still has to end. */
#define S_Q2PX_MAPLOAD_FADE_BACKSTOP_MS (S_Q2PX_MAPLOAD_FADE_MS * 5u)

void S_Q2PX_MapLoadFadeAdvance(int samples, int rate)
{
    if (!s_q2px_mapload_fade_start)
        return;                     /* no fade running: nothing to advance */
    unsigned now = Sys_Milliseconds();
    if (rate > 0 && samples > 0)
        s_q2px_mapload_fade_delivered_ms += (unsigned)((int64_t)samples * 1000 / rate);
    if (Cvar_VariableInteger("s_q2px_fade_trace") > 1)
        Com_Printf("[FADE]   wall +%4u ms, delivered %4u ms, gain %.3f\n",
                   now - s_q2px_mapload_fade_start,
                   s_q2px_mapload_fade_delivered_ms, S_Q2PX_MapLoadFadeGain());
    if (s_q2px_mapload_fade_last_ms) {
        unsigned gap = now - s_q2px_mapload_fade_last_ms;
        if (gap > s_q2px_mapload_fade_worst_gap)
            s_q2px_mapload_fade_worst_gap = gap;
    }
    s_q2px_mapload_fade_last_ms = now;
    s_q2px_mapload_fade_batches++;
}

int OnlineMusic_StreamState(void);   /* online_music.h is client-side */
bool OnlineMusic_ExplicitPlaybackActive(void);
bool OnlineMusic_DemoProfileActive(void);

/* The last value handed to the backend.  Not a setting and not a flag: the
 * number the stream is actually running at, so a test can assert on the
 * boundary instead of on something that merely implies it. */
static _Atomic float s_q2px_last_raw_gain = 1.0f;

/* The menu mute, published for the worker.  The worker cannot call into the UI
 * for it - that state belongs to the main thread - so the main thread leaves
 * the current value here every tick and the worker reads it atomically.  A
 * value one blocking step stale is harmless: it only matters if the mute is
 * toggled during a load, and then it lands on the next tick. */
static _Atomic float s_q2px_mute_published = 1.0f;

float S_Q2PX_LastRawGain(void)
{
    return atomic_load(&s_q2px_last_raw_gain);
}

/* The one place a gain reaches the stream, from either thread. */
static void S_Q2PX_PushRawGainVia_(void (*set)(float), float g)
{
    atomic_store(&s_q2px_last_raw_gain, g);
    set(HA_MusicMixing() ? atomic_load(&s_q2px_mute_published) : g);
}

static void S_Q2PX_PushRawGain_(float g)
{
    if (!s_started || !s_api || !s_api->set_raw_gain)
        return;
    S_Q2PX_PushRawGainVia_(s_api->set_raw_gain, g);
}

/* The curve itself, with no state of its own: both the worker and the
 * reporting path evaluate this, so the two can never drift apart. */
static float S_Q2PX_FadeCurve_(unsigned elapsed_ms, unsigned duration_ms)
{
    if (!duration_ms || elapsed_ms >= duration_ms)
        return 0.0f;
    /* Smoothstep: gentle in, gentle out. */
    float u = (float)elapsed_ms / (float)duration_ms;
    return 1.0f - u * u * (3.0f - 2.0f * u);
}

static void *S_Q2PX_MapLoadFadeThread_(void *arg)
{
    (void)arg;
    /* A private copy.  Nothing below reads a global that the main thread can
     * write, and nothing below writes a global the main thread reads except
     * one atomic used purely for reporting. */
    const s_q2px_fade_job_t job = s_q2px_fade_job;
    float prev = -1.0f;

    while (atomic_load(&s_q2px_fade_thread_run)) {
        float g = S_Q2PX_FadeCurve_(Sys_Milliseconds() - job.start_ms,
                                    job.duration_ms);
        /* The same two multipliers the main thread composes.  A worker that
         * ignored the mute would raise a muted stream the moment a map load
         * started it. */
        g *= atomic_load(&s_q2px_mute_published);
        atomic_store(&s_q2px_fade_worker_phase, 1);
        S_Q2PX_PushRawGainVia_(job.set_gain, g);
        atomic_store(&s_q2px_fade_worker_phase, 2);
        /* The biggest jump between two consecutive updates IS the audibility
         * of the fade - a step is what gets heard as a cut.  Reported by the
         * main thread; printing from this one scrambles the log and is not
         * safe besides. */
        if (prev >= 0.0f && prev - g > atomic_load(&s_q2px_fade_worst_step))
            atomic_store(&s_q2px_fade_worst_step, prev - g);
        prev = g;
        atomic_store(&s_q2px_fade_worker_phase, 3);
        Sys_Sleep(20);
    }
    return NULL;
}

static void S_Q2PX_MapLoadFadeThreadStart_(void)
{
    if (s_q2px_fade_thread_live)
        return;
    /* ON, and it has to be.
     *
     * The ramp has to keep moving across the one indivisible stretch of a load
     * - a single shader-prewarm step measured 1779 ms - and there are exactly
     * two ways to do that: make the load wait, or move the ramp off the load
     * thread.  Making the load wait is forbidden outright: "никакая музыка и
     * НИКОГДА не имеет право вносить тормоза в геймплей", and the version that
     * did it left "Loading clients..." on screen for the length of the fade.
     *
     * This was off for a while after a freeze on disconnect and on quit.  The
     * cause was not the thread: it was a GETTER that released the fade, which
     * stopped and joined this worker from inside the audio path.  Every query
     * is pure now and two contract checks keep it that way.  The worker itself
     * holds a private snapshot, touches one function pointer and two atomics,
     * and is joined before the backend can go away. */
    if (!Cvar_VariableInteger("s_q2px_fade_thread"))
        return;
    /* No backend, no worker.  The snapshot is taken here, on the main thread,
     * while the backend is provably alive. */
    if (!s_started || !s_api || !s_api->set_raw_gain)
        return;
    s_q2px_fade_job.set_gain = s_api->set_raw_gain;
    s_q2px_fade_job.start_ms = s_q2px_mapload_fade_start;
    s_q2px_fade_job.duration_ms = S_Q2PX_MAPLOAD_FADE_MS;
    atomic_store(&s_q2px_fade_worst_step, 0.0f);
    atomic_store(&s_q2px_fade_thread_run, true);
    if (pthread_create(&s_q2px_fade_thread, NULL,
                       S_Q2PX_MapLoadFadeThread_, NULL)) {
        atomic_store(&s_q2px_fade_thread_run, false);
        return;         /* no thread: the frame loop still drives it */
    }
    s_q2px_fade_thread_live = true;
}

/* Must be called before the backend can go away.  After this returns, no
 * other thread holds a pointer into the sound backend. */
void S_Q2PX_MapLoadFadeThreadStop_(void)
{
    if (!s_q2px_fade_thread_live)
        return;
    atomic_store(&s_q2px_fade_thread_run, false);
    if (Cvar_VariableInteger("s_q2px_fade_trace"))
        Com_Printf("[HANG] joining the fade worker, its phase is %d\n",
                   atomic_load(&s_q2px_fade_worker_phase));
    pthread_join(s_q2px_fade_thread, NULL);
    if (Cvar_VariableInteger("s_q2px_fade_trace"))
        Com_Printf("[HANG] joined\n");
    s_q2px_fade_thread_live = false;
}

/* Is anyone the fade was started for still around to acknowledge it?  This is
 * the abandonment rule: not a stopwatch, but "can an acknowledgement still
 * happen at all". */
static bool S_Q2PX_MapLoadFadeOwnerAlive_(void)
{
    if (s_q2px_fade_owners & Q2PX_FADE_OWNER_TEST)
        return true;
    if ((s_q2px_fade_owners & Q2PX_FADE_OWNER_INTRO) && CL_StartupIntro_IsActive())
        return true;
    if ((s_q2px_fade_owners & Q2PX_FADE_OWNER_OGG) && OGG_IsPlaying())
        return true;
    if (s_q2px_fade_owners & Q2PX_FADE_OWNER_ONLINE) {
        int st = OnlineMusic_StreamState();
        if (st == 1 || st == 2 || st == 3)      /* loading, playing, paused */
            return true;
    }
    return false;
}

/* Is there anything a map-load fade would actually take to silence? */
static bool S_Q2PX_MapLoadFadeWanted_(void)
{
    if (CL_StartupIntro_IsActive())
        return true;
    /* Online music only stops if autopause is going to pause it. */
    if (OnlineMusic_StreamState() == 2 &&
        !OnlineMusic_ExplicitPlaybackActive() &&
        !OnlineMusic_DemoProfileActive() &&
        Cvar_VariableInteger("cl_music_online_autopause_game"))
        return true;
    /* And ordinary music - which is what the menu is playing by the time the
     * intro has handed the stream back to it.  Leaving this out is why the cut
     * survived three rounds of fixing the ramp. */
    if (OGG_IsPlaying())
        return true;
    return false;
}

void S_Q2PX_MapLoadFadeBegin(void)
{
    if (s_q2px_mapload_fade_start)
        return;                     /* already fading; do not restart it */
    /* Only fade what is about to stop.  Dipping a stream that keeps playing
     * would replace the cut he reported with a shrug of its own. */
    if (!S_Q2PX_MapLoadFadeWanted_())
        return;
    s_q2px_mapload_fade_start = Sys_Milliseconds();
    if (!s_q2px_mapload_fade_start)
        s_q2px_mapload_fade_start = 1;
    s_q2px_fade_phase = Q2PX_FADE_RUNNING;
    s_q2px_fade_done_at = 0;
    /* Recorded now, because this is the only moment we know what the fade
     * is being run FOR.  The completion is held until one of them
     * acknowledges it, and abandoned only when none of them is left. */
    s_q2px_fade_owners = 0;
    if (CL_StartupIntro_IsActive())
        s_q2px_fade_owners |= Q2PX_FADE_OWNER_INTRO;
    if (OGG_IsPlaying())
        s_q2px_fade_owners |= Q2PX_FADE_OWNER_OGG;
    if (OnlineMusic_StreamState() == 2 &&
        !OnlineMusic_ExplicitPlaybackActive() &&
        !OnlineMusic_DemoProfileActive() &&
        Cvar_VariableInteger("cl_music_online_autopause_game"))
        s_q2px_fade_owners |= Q2PX_FADE_OWNER_ONLINE;
    s_q2px_mapload_fade_reported = false;
    s_q2px_mapload_fade_batches = 0;
    s_q2px_mapload_fade_last_ms = 0;
    s_q2px_mapload_fade_worst_gap = 0;
    s_q2px_mapload_fade_delivered_ms = 0;
    S_Q2PX_PushRawGain_(Q2PX_MusicButtons_MuteGain());
    S_Q2PX_MapLoadFadeThreadStart_();
    if (Cvar_VariableInteger("s_q2px_fade_trace"))
        Com_Printf("[FADE] began, ramp %u ms\n", S_Q2PX_MAPLOAD_FADE_MS);
}

/* Push the current ramp value at the stream.  Called every frame while a map
 * loads, and once more on reset so the next track starts at full volume. */
void S_Q2PX_MapLoadFadeApply(void)
{
    /* The tick, and the ONLY place the phase moves.  It runs from the frame
     * path, the screen path and the registration loops, so it gets called even
     * while the client is grinding through a load - and when it does not get
     * called for a second and a half, the phase simply advances late instead
     * of the completion being lost. */
    if (s_q2px_fade_phase == Q2PX_FADE_RUNNING) {
        unsigned wall = Sys_Milliseconds() - s_q2px_mapload_fade_start;
        if (wall >= S_Q2PX_MAPLOAD_FADE_MS) {
            s_q2px_fade_phase = Q2PX_FADE_DONE;
            s_q2px_fade_done_at = Sys_Milliseconds();
            if (!s_q2px_mapload_fade_reported) {
                s_q2px_mapload_fade_reported = true;
                if (Cvar_VariableInteger("s_q2px_fade_trace"))
                    Com_Printf("[FADE] silent: %u ms of audio delivered over "
                               "%u ms of wall clock, %u batches, worst gap %u ms, "
                               "biggest jump in the ramp %.3f" "\n",
                               s_q2px_mapload_fade_delivered_ms, wall,
                               s_q2px_mapload_fade_batches,
                               s_q2px_mapload_fade_worst_gap,
                               atomic_load(&s_q2px_fade_worst_step));
            }
        }
    } else if (s_q2px_fade_phase == Q2PX_FADE_DONE) {
        /* Held until a consumer acknowledges it - however long that takes.
         * The loading loops call this tick continuously, and the online
         * autopause does not act until the first ACTIVE-map frame, so
         * anything measured in elapsed time here throws the completion away
         * before its consumer ever runs.  It is let go only when nobody who
         * could acknowledge it still exists. */
        if (!S_Q2PX_MapLoadFadeOwnerAlive_()) {
            if (Cvar_VariableInteger("s_q2px_fade_trace"))
                Com_Printf("[FADE] released after %u ms: every owner it was "
                           "started for is gone, so no acknowledgement can "
                           "arrive" "\n",
                           Sys_Milliseconds() - s_q2px_fade_done_at);
            s_q2px_fade_stale_releases++;
            S_Q2PX_MapLoadFadeReset();
            return;
        }
    }

    if (!s_started || !s_api || !s_api->set_raw_gain)
        return;
    /* Two independent multipliers on the same stream, and neither is a volume
     * cvar: the map-load ramp, and the mute the player can hold from the menu
     * button.  They compose - muting during a load leaves both applied - and
     * the ramp is unaware of the mute, which is what keeps its contract
     * testable on its own. */
    Q2PX_MusicButtons_Tick();
    float mute = Q2PX_MusicButtons_MuteGain();
    atomic_store(&s_q2px_mute_published, mute);
    float g = S_Q2PX_MapLoadFadeGain() * mute;
    S_Q2PX_PushRawGain_(g);
    /* Trace what actually reaches the source, ten times a second.  That is
     * what the player hears; the per-batch trace could only ever speak at
     * the moments a batch happened to arrive. */
    if (s_q2px_mapload_fade_start &&
        Cvar_VariableInteger("s_q2px_fade_trace") > 1) {
        static unsigned last;
        unsigned now = Sys_Milliseconds();
        if (now - last >= 100) {
            last = now;
            Com_Printf("[FADE]   source gain %.3f at +%u ms\n",
                       g, now - s_q2px_mapload_fade_start);
        }
    }
}

/* The acknowledgement.  A consumer that has acted on the completion calls
 * this, and only then does the latch let go. */
/*
 * s_q2px_fade_fixture - the timeline this state machine exists for.
 *
 * A map load can stop the client for well over a second, so the first poll
 * after it can easily arrive later than the whole ramp plus its hold.  The
 * old design released the fade from inside the GETTER at that point, so the
 * completion was thrown away by the very call that came to look for it, and
 * the deferred track switch, the intro finisher and the online autopause
 * stayed pending for ever.  Every test missed it because every test polled
 * continuously.
 *
 * The stall is simulated by moving the fade's own clock rather than by
 * blocking the client, so the case is deterministic and takes no time.
 */
void S_Q2PX_MapLoadFadeFixture_f(void)
{
    unsigned stall = S_Q2PX_MAPLOAD_FADE_MS + S_Q2PX_MAPLOAD_FADE_HOLD_MS + 1000;
    int failures = 0;

    S_Q2PX_MapLoadFadeReset();

    /* Start one directly: what is under test is the state machine, not the
     * decision about whether anything is worth fading. */
    s_q2px_mapload_fade_start = Sys_Milliseconds();
    if (!s_q2px_mapload_fade_start)
        s_q2px_mapload_fade_start = 1;
    s_q2px_fade_phase = Q2PX_FADE_RUNNING;
    s_q2px_fade_owners = Q2PX_FADE_OWNER_TEST;
    s_q2px_fade_done_at = 0;
    s_q2px_mapload_fade_reported = true;   /* keep the log to this fixture */

    if (!S_Q2PX_MapLoadFadeActive()) {
        Com_Printf("[FADEFIX] FAIL the fade did not start\n");
        failures++;
    }

    /* ---- the stall: fade + hold + a second, with NO poll at all ---- */
    s_q2px_mapload_fade_start -= stall;

    /* ---- and now the first poll after it ---- */
    S_Q2PX_MapLoadFadeApply();

    bool done = S_Q2PX_MapLoadFadeDone();
    float gain = S_Q2PX_MapLoadFadeGain();
    Com_Printf("[FADEFIX] first poll %u ms after the fade began: done=%d gain=%.3f\n",
               stall, (int)done, gain);
    if (!done) {
        Com_Printf("[FADEFIX] FAIL the completion was erased before anyone could consume it\n");
        failures++;
    }
    if (gain != 0.0f) {
        Com_Printf("[FADEFIX] FAIL a completed fade is not silent (gain %.3f)\n", gain);
        failures++;
    }

    /* ---- it stays latched however many times it is read ---- */
    for (int i = 0; i < 5; i++) {
        (void)S_Q2PX_MapLoadFadeGain();
        if (!S_Q2PX_MapLoadFadeDone()) {
            Com_Printf("[FADEFIX] FAIL reading the gain released the fade\n");
            failures++;
            break;
        }
    }

    /* ---- the consumer acknowledges it, exactly once ---- */
    S_Q2PX_MapLoadFadeReset();
    if (S_Q2PX_MapLoadFadeDone()) {
        Com_Printf("[FADEFIX] FAIL the completion survived its acknowledgement, so a consumer would act twice\n");
        failures++;
    }
    if (S_Q2PX_MapLoadFadeGain() != 1.0f) {
        Com_Printf("[FADEFIX] FAIL the stream was left quiet after the acknowledgement\n");
        failures++;
    }

    /* ---- a LATE consumer: the loading loops tick for far longer than the
     *      old two-second timeout, and the consumer only runs when the map
     *      goes active.  The completion has to survive all of it. ---- */
    s_q2px_mapload_fade_start = Sys_Milliseconds() - stall;
    s_q2px_fade_phase = Q2PX_FADE_RUNNING;
    s_q2px_fade_owners = Q2PX_FADE_OWNER_TEST;   /* an owner that is alive */
    S_Q2PX_MapLoadFadeApply();                   /* -> DONE */
    if (!S_Q2PX_MapLoadFadeDone()) {
        Com_Printf("[FADEFIX] FAIL the ramp did not complete\n");
        failures++;
    }
    /* 400 ticks, and a clock moved a long way past the old timeout. */
    s_q2px_fade_done_at = Sys_Milliseconds() - 60000u;
    for (int i = 0; i < 400; i++)
        S_Q2PX_MapLoadFadeApply();
    int seen = 0;
    if (S_Q2PX_MapLoadFadeDone())
        seen++;                                  /* the late consumer looks */
    if (seen != 1) {
        Com_Printf("[FADEFIX] FAIL a late consumer saw the completion %d times - the loading loop erased it\n", seen);
        failures++;
    } else {
        S_Q2PX_MapLoadFadeReset();               /* it acts, once */
        if (S_Q2PX_MapLoadFadeDone()) {
            Com_Printf("[FADEFIX] FAIL it could act twice\n");
            failures++;
        }
    }
    Com_Printf("[FADEFIX] late consumer after 400 ticks and a 60 s clock: seen=%d\n", seen);

    /* ---- and a fade whose owners are all gone is still let go ---- */
    s_q2px_mapload_fade_start = Sys_Milliseconds() - stall;
    s_q2px_fade_phase = Q2PX_FADE_RUNNING;
    s_q2px_fade_owners = Q2PX_FADE_OWNER_ONLINE; /* and nothing is playing */
    S_Q2PX_MapLoadFadeApply();                   /* -> DONE */
    S_Q2PX_MapLoadFadeApply();                   /* -> abandoned */
    if (S_Q2PX_MapLoadFadeActive() || S_Q2PX_MapLoadFadeGain() != 1.0f) {
        Com_Printf("[FADEFIX] FAIL a fade with no owner left outlived the load, muting whatever plays next\n");
        failures++;
    }

    Com_Printf("[FADEFIX] %s (%d failure%s)\n",
               failures ? "RED" : "GREEN", failures, failures == 1 ? "" : "s");
}

void S_Q2PX_MapLoadFadeReset(void)
{
    S_Q2PX_MapLoadFadeThreadStop_();    /* no writer left after this line */
    s_q2px_fade_phase = Q2PX_FADE_IDLE;
    s_q2px_fade_owners = 0;
    s_q2px_fade_done_at = 0;
    s_q2px_mapload_fade_start = 0;
    s_q2px_mapload_fade_reported = false;
    /* Establish the postcondition here, while the backend is still alive,
     * rather than leaving it to whichever update happens next.
     *
     * "Full volume" means full for the RAMP - it must not undo a mute the
     * player is holding from the menu button.  Restoring a flat 1.0 here is
     * what he heard as "в моменте проносится включение звука... щелчок" when a
     * map load ended the ramp on a muted stream: one frame at full gain before
     * the next tick put the mute back. */
    S_Q2PX_PushRawGain_(Q2PX_MusicButtons_MuteGain());
}

/* HF1 qualification D2: the map-load fade across one main-thread stall while
 * the snd_hf1_stream fixture plays.  `snd_hf1_fade <stall_ms> [quit]`: the fade
 * starts as a map load starts it (worker thread included); 300 ms later the
 * main thread stops for <stall_ms> in one piece, as a shader prewarm step does;
 * then the loading loops' tick runs until the ramp completes and is
 * acknowledged.  Times are printed on the QPC clock of the helper's log. */
#if USE_OPENAL
#define HF1_QPC_MS()    QALB_QpcMs()
#else
#define HF1_QPC_MS()    ((double)Sys_Milliseconds())
#endif

static struct {
    bool        active, stalled, quit;
    unsigned    start, stall_ms;
} hf1_fade;

static void S_HF1Fade_f(void)
{
    if (!S_HF1FixtureAllowed())
        return;
    if (!s_started || cls.state == ca_active || !hf1_stream.active) {
        Com_Printf("HF1FADE: needs the snd_hf1_stream fixture playing in the menu state\n");
        return;
    }
    S_Q2PX_MapLoadFadeReset();
    memset(&hf1_fade, 0, sizeof(hf1_fade));
    hf1_fade.stall_ms = Q_clip(atoi(Cmd_Argc() > 1 ? Cmd_Argv(1) : "1800"), 0, 5000);
    hf1_fade.quit = Cmd_Argc() > 2 && !strcmp(Cmd_Argv(2), "quit");
    /* As S_Q2PX_MapLoadFadeBegin, with the fixture as the owner. */
    s_q2px_mapload_fade_start = Sys_Milliseconds();
    if (!s_q2px_mapload_fade_start)
        s_q2px_mapload_fade_start = 1;
    s_q2px_fade_phase = Q2PX_FADE_RUNNING;
    s_q2px_fade_done_at = 0;
    s_q2px_fade_owners = Q2PX_FADE_OWNER_TEST;
    s_q2px_mapload_fade_reported = true;    /* the fixture prints its own line */
    s_q2px_mapload_fade_batches = 0;
    s_q2px_mapload_fade_last_ms = 0;
    s_q2px_mapload_fade_worst_gap = 0;
    s_q2px_mapload_fade_delivered_ms = 0;
    S_Q2PX_PushRawGain_(Q2PX_MusicButtons_MuteGain());
    S_Q2PX_MapLoadFadeThreadStart_();
    hf1_fade.start = Sys_Milliseconds();
    hf1_fade.active = true;
    Com_Printf("HF1FADE: begin at qpc %.3f, worker %s, stall %u ms\n", HF1_QPC_MS(),
               s_q2px_fade_thread_live ? "on" : "off", hf1_fade.stall_ms);
}

static void S_HF1FadeTick(void)
{
    if (!hf1_fade.active)
        return;
    if (!s_started) {
        hf1_fade.active = false;
        S_Q2PX_MapLoadFadeReset();
        return;
    }
    if (!hf1_fade.stalled && Sys_Milliseconds() - hf1_fade.start >= 300) {
        hf1_fade.stalled = true;
        double from = HF1_QPC_MS();
        Sys_Sleep(hf1_fade.stall_ms);
        Com_Printf("HF1FADE: stall from qpc %.3f to %.3f\n", from, HF1_QPC_MS());
    }
    S_Q2PX_MapLoadFadeApply();      /* what the loading loops call */
    if (!S_Q2PX_MapLoadFadeDone())
        return;
    Com_Printf("HF1FADE: done at qpc %.3f, worker's biggest commanded step %.4f\n",
               HF1_QPC_MS(), atomic_load(&s_q2px_fade_worst_step));
    hf1_fade.active = false;
    S_Q2PX_MapLoadFadeReset();      /* the acknowledgement */
    if (hf1_fade.quit) {
        Cmd_ExecuteString(&cmd_buffer, "soundinfo");
        Cmd_ExecuteString(&cmd_buffer, "al_bridge_info");
        Com_Quit(NULL, ERR_DISCONNECT);
    }
}

/* The curve alone, and the phase it belongs to.  Nothing here changes any
 * state: the fade is released by an acknowledgement or by losing every owner,
 * never by being looked at. */
static float S_Q2PX_MapLoadFadeGain_Raw_(void)
{
    if (s_q2px_fade_phase == Q2PX_FADE_DONE)
        return 0.0f;
    if (!s_q2px_mapload_fade_start)
        return 1.0f;
    return S_Q2PX_FadeCurve_(Sys_Milliseconds() - s_q2px_mapload_fade_start,
                            S_Q2PX_MAPLOAD_FADE_MS);
}

/* Is a ramp running?  Pure, like every other query here.  It exists as a
 * separate call because the diagnostics inside the audio path need to ask
 * without going anywhere near the thread-stopping Reset. */
bool S_Q2PX_MapLoadFadeActive(void)
{
    return s_q2px_fade_phase != Q2PX_FADE_IDLE;
}

/* PURE.  Reading the gain must never change the fade: it used to release it
 * once the ramp was fade+hold old, which threw the completion away before the
 * consumer that was waiting for it ever got to look. */
float S_Q2PX_MapLoadFadeGain(void)
{
    switch (s_q2px_fade_phase) {
    case Q2PX_FADE_DONE:
        return 0.0f;
    case Q2PX_FADE_RUNNING:
        return S_Q2PX_MapLoadFadeGain_Raw_();
    default:
        return 1.0f;
    }
}

/* PURE, and LATCHED.  Stays true from the moment the ramp reaches silence
 * until a consumer acknowledges it with S_Q2PX_MapLoadFadeReset(), however long
 * the client took to come back and ask. */
bool S_Q2PX_MapLoadFadeDone(void)
{
    return s_q2px_fade_phase == Q2PX_FADE_DONE;
}

void S_RawSamples(int samples, int rate, int width, int channels, const void *data)
{
    if (s_started && s_active)
        s_api->raw_samples(samples, rate, width, channels, data, 1.0f);
}

int S_GetSampleRate(void)
{
    if (s_api && s_api->get_sample_rate)
        return s_api->get_sample_rate();
    return 0;
}

bool S_SupportsFloat(void)
{
    return s_supports_float;
}

/* Q2PRO-X 2026-04-26: raw-sample pause reason mask.
 *
 * Two callers can independently pause the raw stream:
 *   - manual `ogg pause` / OGG playback control (S_RAW_PAUSE_USER)
 *   - demo audio freeze via S_PauseAllChannels (S_RAW_PAUSE_ALL)
 *
 * Before the mask, demo resume blindly called pause_raw_samples(false)
 * and could clear an active manual ogg pause.  Each caller now sets/
 * clears its own bit; the actual backend pause is gated on the mask
 * being non-zero, so the stream stays paused as long as any reason
 * holds. */
typedef enum {
    S_RAW_PAUSE_USER = 1u << 0,   /* S_PauseRawSamples (e.g. OGG manual pause) */
    S_RAW_PAUSE_ALL  = 1u << 1,   /* S_PauseAllChannels (demo audio freeze)    */
} s_raw_pause_reason_t;

static unsigned s_raw_pause_mask;

static void S_ApplyRawPause(void)
{
    if (s_api && s_api->pause_raw_samples)
        s_api->pause_raw_samples(s_raw_pause_mask != 0);
}

void S_PauseRawSamples(bool paused)
{
    if (paused) s_raw_pause_mask |= S_RAW_PAUSE_USER;
    else        s_raw_pause_mask &= ~S_RAW_PAUSE_USER;
    S_ApplyRawPause();
}

void S_PauseAllChannels(bool paused)
{
    if (s_api && s_api->pause_all_channels)
        s_api->pause_all_channels(paused);
    /* Also halt the raw-sample stream so background music / Ogg
     * tracks freeze too — without this the stream keeps buffering
     * past the pause point and produces a jarring time-skip on
     * resume.  Composes via the reason mask so a manual ogg pause
     * (S_RAW_PAUSE_USER) survives a demo resume. */
    if (paused) s_raw_pause_mask |= S_RAW_PAUSE_ALL;
    else        s_raw_pause_mask &= ~S_RAW_PAUSE_ALL;
    S_ApplyRawPause();
}

// =======================================================================
// Update sound buffer
// =======================================================================

int S_BuildSoundList(int *sounds)
{
    int             i, num, count;
    centity_state_t *ent;

    if (cls.state != ca_active || !s_active || sv_paused->integer || !s_ambient->integer)
        return 0;

    for (i = count = 0; i < cl.frame.numEntities; i++) {
        num = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        ent = &cl.entityStates[num];
        if (s_ambient->integer == 2 && !ent->modelindex) {
            sounds[i] = 0;
        } else if (s_ambient->integer == 3 && ent->number != listener_entnum) {
            sounds[i] = 0;
        } else {
            sounds[i] = ent->sound;
            if (ent->sound)
                count++;
        }
    }

    return count;
}

/*
=================
S_SpatializeOrigin

Used for spatializing channels and autosounds
=================
*/
void S_SpatializeOrigin(const vec3_t origin, float master_vol, float dist_mult, float *left_vol, float *right_vol, bool stereo)
{
    vec_t       dot;
    vec_t       dist;
    vec_t       lscale, rscale, scale;
    vec3_t      source_vec;

// calculate stereo separation and distance attenuation
    VectorSubtract(origin, listener_origin, source_vec);

    dist = VectorNormalize(source_vec);
    dist -= SOUND_FULLVOLUME;
    if (dist < 0)
        dist = 0;           // close enough to be at full volume
    dist *= dist_mult;      // different attenuation levels

    if (!stereo || !dist_mult) {
        // no attenuation = no spatialization
        rscale = 1.0f;
        lscale = 1.0f;
    } else {
        dot = DotProduct(listener_right, source_vec);
        rscale = 0.5f * (1.0f + dot);
        lscale = 0.5f * (1.0f - dot);
    }

    // add in distance effect
    scale = (1.0f - dist) * rscale;
    *right_vol = master_vol * scale;
    if (*right_vol < 0)
        *right_vol = 0;

    scale = (1.0f - dist) * lscale;
    *left_vol = master_vol * scale;
    if (*left_vol < 0)
        *left_vol = 0;
}

// =======================================================================
// Live OS default-device follow — dead-audio recovery retry (PO 2026-07-10)
// =======================================================================
/* Armed by S_RequestDeviceFollowRestart() (called from al.c AL_CheckDeviceSwitch
 * when the WASAPI default-device follow fires a snd_restart).  Serviced from
 * S_Update in the region that ALWAYS runs, even while s_started == SS_NOT, so it
 * can recover from a rapid default-device switch whose reopen transiently failed
 * — the normal ~1/sec follow poll lives in AL_Update, which never runs while
 * audio is dead. */
static bool     s_dev_follow_restart_wanted;
static int      s_dev_follow_attempts;
static unsigned s_dev_follow_next_ms;
static int      s_dev_follow_enable_want;   // user's s_enable captured while audio was up

#define S_DEV_FOLLOW_RETRY_MS   400   // backoff between recovery snd_restarts

void S_RequestDeviceFollowRestart(void)
{
    /* The follow only fires while sound is actively running on OpenAL, so
     * s_enable here is the user's genuine "sound on" setting (> SS_NOT), never
     * a real disable.  If sound is somehow not enabled, there is nothing to
     * recover — leave the retry disarmed. */
    if (!s_enable || s_enable->integer <= SS_NOT)
        return;
    s_dev_follow_enable_want    = s_enable->integer;
    s_dev_follow_restart_wanted = true;
    s_dev_follow_attempts       = 0;
    s_dev_follow_next_ms        = Sys_Milliseconds() + S_DEV_FOLLOW_RETRY_MS;
}

void S_GetDeviceFollowRetry(bool *armed, int *attempts)
{
    if (armed)    *armed    = s_dev_follow_restart_wanted;
    if (attempts) *attempts = s_dev_follow_attempts;
}

// Serviced from S_Update BEFORE the `!s_started` early-out.
static void S_ServiceDeviceFollowRetry(void)
{
    if (!s_dev_follow_restart_wanted)
        return;

    if (s_started != SS_NOT) {
        /* Audio is up again (OpenAL, or a DMA fallback) — the follow-restart
         * completed.  Disarm. */
        s_dev_follow_restart_wanted = false;
        s_dev_follow_attempts       = 0;
        return;
    }

    // s_started == SS_NOT: the reopen failed. Retry on a bounded backoff.
    unsigned now = Sys_Milliseconds();
    if (now < s_dev_follow_next_ms)
        return;

    if (s_dev_follow_attempts >= S_DEVICE_FOLLOW_MAX_RETRIES) {
        /* Give up: the device is truly gone or the backend keeps failing.
         * Don't storm snd_restart forever.  Restore the user's sound-enable
         * (a failed S_Init clobbers it to SS_NOT via FROM_CODE) so a later
         * manual snd_restart or the device coming back can still recover. */
        s_dev_follow_restart_wanted = false;
        if (s_enable && s_enable->integer <= SS_NOT)
            Cvar_SetInteger(s_enable, s_dev_follow_enable_want, FROM_CODE);
        OGG_SoundRestartAbandoned();
        return;
    }

    /* S_Init's fail path sets `Cvar_SetInteger(s_enable, s_started, FROM_CODE)`,
     * so a failed reopen leaves s_enable == SS_NOT.  Restore the captured
     * "sound on" value first, otherwise the next S_Init hits its
     * `s_enable <= SS_NOT` early-return and audio stays dead. */
    if (s_enable && s_enable->integer <= SS_NOT)
        Cvar_SetInteger(s_enable, s_dev_follow_enable_want, FROM_CODE);

    s_dev_follow_attempts++;
    s_dev_follow_next_ms = now + S_DEV_FOLLOW_RETRY_MS;
    Cbuf_AddText(&cmd_buffer, "snd_restart\n");
}

/*
============
S_Update

Called once each time through the main loop
============
*/
/* HF1 round 5 qualification fixture for cold starts (their steps run from a
 * config, which fixture commands refuse): `+set snd_hf1_follow_at_ms N` runs
 * the device-follow restart once, N ms after the first OpenAL backend is up.
 * Command line only, and only with snd_qualification. */
static void S_HF1FollowAtService(void)
{
    static cvar_t *follow_at;
    static unsigned up_at;
    static bool done;
    if (done || !S_QualificationFixtures())
        return;
    if (!follow_at)
        follow_at = Cvar_GetCommandLineOnly("snd_hf1_follow_at_ms", "0", CVAR_SESSION_ONLY);
    if (follow_at->integer <= 0 || s_started != SS_OAL)
        return;
    if (!up_at)
        up_at = Sys_Milliseconds();
    if (Sys_Milliseconds() - up_at < (unsigned)follow_at->integer)
        return;
    done = true;
#if USE_OPENAL
    AL_HF1FollowFixture();
#endif
}

void S_Update(void)
{
    S_HF1FollowAtService();

    /* This must precede the generic CVAR_SOUND restart branch: a failed follow
     * init may have clobbered s_enable to SS_NOT, and the recovery service must
     * restore the captured value before any queued restart is processed. */
    S_ServiceDeviceFollowRetry();

#if USE_OPENAL
    /* HF1: the 32-bit helper's start/failure is noticed here, in the part of
     * the update that runs while sound is down, and turns into one restart.
     * The restart runs right here rather than through the command buffer: a
     * script's `wait` pauses that buffer and would hold sound down for its
     * whole length.  Never in the middle of a map load or registration. */
    static bool bridge_restart_wanted;
    if (QALB_Service())
        bridge_restart_wanted = true;
    if (bridge_restart_wanted && cls.state != ca_loading && !s_registering) {
        bridge_restart_wanted = false;
        CL_RestartSound();
        return;
    }
    /* HF1 round 6: voice chat switched on while the running sound keeps no
     * sources for it - the same direct restart, for the same reason. */
    if (s_voice_restart_wanted && cls.state != ca_loading && !s_registering) {
        s_voice_restart_wanted = false;
        CL_RestartSound();
        return;
    }
    /* HF1 round 7: the OpenAL driver choice changed - the same direct
     * restart, never in the middle of a map load or registration. */
    if (s_driver_restart_wanted && cls.state != ca_loading && !s_registering) {
        s_driver_restart_wanted = false;
        int want = Q_clip(Cvar_VariableInteger("al_provider"), 0, 3);
        if (S_DriverChoiceNeedsRestart(want)) {
            Com_Printf("Sound: OpenAL driver changed to %s: restarting sound.\n", QAL_ProviderName(want));
            CL_RestartSound();
            return;
        }
    }
#endif

    if ((cvar_modified & CVAR_SOUND) || s_restart_requested) {
        Cbuf_AddText(&cmd_buffer, "snd_restart\n");
        cvar_modified &= ~CVAR_SOUND;
        s_restart_requested = false;
        return;
    }

    if (!s_started)
        return;

    // if the loading plaque is up, clear everything
    // out to make sure we aren't looping a dirty
    // dma buffer while loading
    if (cls.state == ca_loading) {
        // S_ClearBuffer should be already done in S_StopAllSounds
        return;
    }

    // set listener entity number
    // other parameters should be already set up by CL_CalcViewValues
    if (cls.state != ca_active) {
        listener_entnum = -1;
    } else {
        listener_entnum = cl.frame.clientNum + 1;
    }

    /* Q2PRO-X: hold the map-load ramp on the stream every frame; the gain
     * applies to audio already queued, so it cannot wait for the next batch. */
    S_Q2PX_MapLoadFadeApply();

    OGG_Update();
    /* Q2PRO-X 1.4 TZ 2026-06-12 — online music (M1) decode pump.  Runs on the
     * sound update like OGG_Update so raw_samples is only ever fed from this
     * thread.  No-op unless an online track is loading/playing. */
    extern void OnlineMusic_StreamPump(void);
    /* Focus only mutes output. Music must keep decoding/draining so an intro
     * can finish (including a background connection), and online playback
     * returns at the current position. Explicit pause is owned by each bus. */
    OnlineMusic_StreamPump();
    HealthAmbient_Pump();
    UI_WeatherAudio();
    S_HF1SceneTick();       // HF1 qualification fixtures; inert unless started
    S_HF1StreamTick();
    S_HF1LoadTick();
    S_HF1FadeTick();

    s_api->update();
#if USE_OPENAL
    if (s_started == SS_OAL)
        QALB_EndFrame();
#endif

    /* Q2PRO-X: ambient loop frame list is accumulated by the
     * client (avfx.c, etc.) BEFORE S_Update runs and consumed by
     * the backend inside s_api->update().  Reset count after the
     * backend pass so next frame's S_AddAmbientLoop calls start
     * from an empty list. */
    s_num_ambient_loops = 0;
    /* Q2PRO-X 2026-05-23 — and reset the "AVFX audio ran this frame"
     * flag.  CL_AVFX_UpdateAudio sets it true before the backend
     * pass; the backend's stale-cleanup pass reads it and we clear
     * it here so the next frame starts fresh.  If AVFX doesn't run
     * (transient frame skip), the flag stays false and reservations
     * are kept intact. */
    s_avfx_audio_ran_this_frame = false;
}
