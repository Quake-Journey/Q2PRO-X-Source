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

#pragma once

#define CHAN_FOOTSTEP   8

// Per-weapon volume control: weapon sound family enum.
typedef enum {
    WSG_NONE = 0,
    WSG_BLASTER,
    WSG_SHOTGUN,
    WSG_SUPERSHOTGUN,
    WSG_MACHINEGUN,
    WSG_CHAINGUN,
    WSG_HANDGRENADE,
    WSG_GRENADELAUNCHER,
    WSG_ROCKETLAUNCHER,
    WSG_HYPERBLASTER,
    WSG_RAILGUN,
    WSG_BFG,
    WSG_PLAYER,     // player movement sounds (jump, land, fall)
    WSG_AMBIENT,    // ambient/world loop sounds (movers, hums, environment)
    WSG_PICKUP,     // item pickup sounds (health, armor, ammo, weapons, keys, powerups)
    WSG_ENVIRONMENT,// world interaction (glass, doors, buttons, debris, platforms)
    WSG_VOICE,      // player voice (pain, death, taunts)
    WSG_MONSTER,    // monster/enemy sounds (voice, weapons, movement)
    WSG_ANNOUNCER,  // game announcer ("computer updated", "secret area", etc.)
    WSG_INTERFACE,  // menu/UI sounds (menu navigate, select, back)
    WSG_AVFX,       // Q2PRO-X AVFX sounds (q2prox/avfx/*) — own cl_avfx_audio_volume,
                    // must NOT be scaled by s_other_volume / s_ambient_volume
    WSG_HITSOUND,   // local confirmed-damage feedback, independent of weapon/UI gain
    WSG_COUNT
} weapon_sound_group_t;

void S_Init(void);
void S_Shutdown(void);

// if origin is NULL, the sound will be dynamically sourced from the entity
void S_StartSound(const vec3_t origin, int entnum, int entchannel,
                  qhandle_t sfx, float fvol, float attenuation, float timeofs);
/* Stop every queued/playing sound owned by one synthetic or real entity.
 * This is intentionally narrower than S_StopAllSounds: AVFX can retire a
 * client-only moving voice without muting unrelated gameplay audio. */
void S_StopEntitySounds(int entnum);
void S_StartTaggedSound(const vec3_t origin, int entnum, int entchannel,
                        qhandle_t hSfx, float vol, float attenuation, float timeofs,
                        weapon_sound_group_t weapon_group);
void S_ParseStartSound(void);
void S_StartLocalSound(const char *s);
void S_StartLocalSoundOnce(const char *s);

/* Q2PRO-X 2026-05-01 — AVFX ambient layer enum.  Each AVFX
 * ambient bed (rain, wind, etc.) corresponds to one layer; the
 * sound system reserves a stable channel per layer so one-shots
 * can't steal it.  Values 1..N to keep 0 as "untagged / legacy"
 * for any existing caller that hasn't been migrated. */
typedef enum {
    AVFX_AMBIENT_NONE       = 0,    /* legacy untagged */
    AVFX_AMBIENT_RAIN       = 1,
    AVFX_AMBIENT_HEAVY_RAIN = 2,
    AVFX_AMBIENT_WIND       = 3,
    AVFX_AMBIENT_SNOW_WIND  = 4,
    AVFX_AMBIENT_WATER_MURMUR = 5,
    AVFX_AMBIENT_UNDERWATER_RAIN = 6,
    AVFX_AMBIENT_DUST_WIND  = 7,
    /* Q2PRO-X 2026-07-19 — AVFX Black Hole Package 2 presence beds.  Two
     * stable reserved layers driven once per frame and crossfaded by the
     * resolved Black-Hole presence; low = structural sub-bass pressure,
     * high = shear/tearing texture. */
    AVFX_AMBIENT_BLACKHOLE_LOW  = 8,
    AVFX_AMBIENT_BLACKHOLE_HIGH = 9,
    AVFX_AMBIENT_LAYER_COUNT,
    MENU_WEATHER_LAYER = AVFX_AMBIENT_LAYER_COUNT
} avfx_ambient_layer_t;

void S_StopMenuWeather(void);
void S_MenuWeatherLoop(const char *bed, float gain);
void S_MenuThunder(qhandle_t sound, float gain);

/* Q2PRO-X: client-driven listener-relative ambient looping sound.
 * Call once per frame for each loop you want active — the loop fades
 * out automatically as soon as you stop calling it.  Designed for
 * AVFX environmental beds (rain, wind, water murmur, snow wind,
 * underwater rain) where the ambient state is computed on the
 * client side rather than driven from server entity state.
 *   sfx   — handle from S_RegisterSound (silently ignored if 0)
 *   vol   — master gain [0..1]
 *   layer — AVFX_AMBIENT_* enum.  Layer-tagged ambient channels
 *           are RESERVED — normal S_PickChannel() skips them, so
 *           one-shots can't evict the ambient bed.  Pass
 *           AVFX_AMBIENT_NONE for "no specific layer" to keep the
 *           legacy "any free channel" behaviour, but new callers
 *           should always tag with a real layer.
 * No-op when s_started is false.  Calls accumulate into a frame
 * list that S_Update consumes; duplicate sfx handles merge their
 * volume (max). */
void S_AddAmbientLoop(qhandle_t sfx, float vol, int layer);
/* Positional counterpart for persistent client-driven beds.  `origin` is a
 * live world-space position and is refreshed every submitted frame; stopping
 * submission tears the reserved layer down through the normal stale pass. */
void S_AddAmbientLoopAt(qhandle_t sfx, float vol, int layer,
                        const vec3_t origin, float attenuation);

/* Q2PRO-X 2026-05-01 — explicit shutdown for ambient layer
 * channels.  Use when the AVFX master toggle goes off so all
 * reserved ambient channels stop playing immediately.  The
 * per-frame stale-cleanup pass only runs when at least one
 * ambient loop is being submitted (so SYNC_SLEEP_10 throttle
 * doesn't trigger false cleanup), so explicit shutdown is the
 * correct path when AVFX intends to fully stop. */
void S_StopAllAmbientLoops(void);

/* Q2PRO-X 2026-05-23 — `CL_AVFX_UpdateAudio` calls this once per
 * frame, after its early-return guards but before any S_AddAmbientLoop
 * submissions, to signal the sound backend that AVFX had a real
 * chance to populate the ambient list this frame.  The backend's
 * stale ambient-channel cleanup uses that signal to decide whether
 * a missing layer is "intentionally off" (kill the reserved channel)
 * versus "transient frame skip — keep the channel alive".  Fixes a
 * wind/rain loop persisting forever after the user disables the
 * AVFX profile + the corresponding audio cvar (PO 2026-05-23). */
void S_NoteAvfxAudioRanThisFrame(void);

void S_FreeAllSounds(void);
void S_StopAllSounds(void);
void S_Update(void);

void S_Activate(void);

/* Q2PRO-X: set runtime gain multiplier [0..1]. Applied on top of
 * s_volume without touching the cvar. 1.0 = full volume (passthrough),
 * 0.0 = muted. Driven by screen.c each frame — smooth OLED idle fade
 * uses intermediate values, app-inactive mute snaps to 0/1. */
void S_SetRuntimeGain(float gain);

/* Q2PRO-X: install or clear the demo-playback master volume
 * override. While active (v in [0..1]), the sound mixer uses
 * `v` as the master gain in place of `s_volume->value`. Pass a
 * negative value to clear. The `s_volume` cvar itself is NEVER
 * modified — so the user's live-game volume is preserved across
 * demo sessions even if the process dies mid-playback (alt+F4
 * / crash / forced `disconnect`): the override is in-memory only
 * and vanishes with the process, leaving the saved config
 * untouched. */
void S_SetVolumeOverride(float v);

void S_BeginRegistration(void);
qhandle_t S_RegisterSound(const char *sample);
void S_EndRegistration(void);

#define MAX_RAW_SAMPLES     8192

/* HF1: true while S_Init waits for the 32-bit audio helper to start. */
bool S_BackendPending(void);
/* UI eligibility uses the running backend, including a bridge fallback.
 * Unknown/general settings stay editable; this never changes saved values. */
bool S_MenuSettingAvailable(const char *name);
void S_ShutdownHelpers(void);
/* HF1: the qualification fixtures exist (process started with
 * `+set snd_qualification 1`). */
bool S_QualificationFixtures(void);
/* HF1 "Servers cannot control sound": a sound-control command handler asks
 * first (true = refused, one notice per connection); the notice re-arms on
 * disconnect. */
bool S_ServerControlCommandRefused(void);
void S_ServerControlNoticeReset(void);
void S_RawSamples(int samples, int rate, int width, int channels, const void *data);
int S_GetSampleRate(void);
bool S_SupportsFloat(void);
/* HF1 round 5: changes every time a sound backend starts (driver switch,
 * snd_restart, the 32-bit helper becoming ready or failing, a device
 * follow).  A producer of streamed sound that chose its output rate and sample
 * format for one backend compares it and re-chooses them for the new one. */
unsigned S_BackendGeneration(void);
/* HF1 round 6: voice chat went from off to on in this session.  If the running
 * sound kept no sources for it (it started with voice chat off on a driver
 * that ran out), sound restarts once to keep them. */
void S_VoiceChatSwitchedOn(void);
void S_PauseRawSamples(bool paused);

/* Q2PRO-X: pause / resume EVERY active sound source so audio freezes
 * when demo playback is paused and resumes from the same sample
 * position when playback continues. Wider than S_PauseRawSamples,
 * which only halts the streaming raw buffer (Ogg music). Safe to
 * call repeatedly with the same state — backends are idempotent. */
void S_PauseAllChannels(bool paused);

/* Q2PRO-X 1.5: map-load music fade.  A map load ramps the raw music stream down
 * over a couple of seconds instead of cutting it.  Reads and writes no cvar -
 * the volume settings keep their values; this is a multiplier on the way to the
 * mixer, applied by the two raw-stream gain points. */
void  S_Q2PX_MapLoadFadeBegin(void);
void  S_Q2PX_MapLoadFadeReset(void);
float S_Q2PX_MapLoadFadeGain(void);
bool  S_Q2PX_MapLoadFadeDone(void);
/* Every raw-stream submission during the fade reports its own duration; the
 * ramp advances by delivered audio, so a load that starves the pump does not
 * silently skip the fade. */
void  S_Q2PX_MapLoadFadeAdvance(int samples, int rate);
/* Push the ramp at the stream gain.  Must run every frame while a map
 * loads, because the gain applies to audio already queued. */
void  S_Q2PX_MapLoadFadeApply(void);
/* Pure: a ramp is running.  Every query here is pure - the fade is released by
 * an acknowledgement (S_Q2PX_MapLoadFadeReset) or by losing every owner it was
 * started for, never by being read.  This one exists separately so the audio
 * path can ask without touching the thread-stopping Reset. */
bool  S_Q2PX_MapLoadFadeActive(void);
/* The last gain actually handed to the raw stream.  For tests that must assert
 * on what the audio is running at rather than on a flag that implies it. */
float S_Q2PX_LastRawGain(void);
void  S_Q2PX_MapLoadFadeFixture_f(void);
/* Ordinary (non-intro) music is on the raw stream right now. */
bool  OGG_IsPlaying(void);

typedef struct {
    bool     active;
    bool     paused;
    uint32_t track_index;
    uint64_t session_seed;
    double   visual_seconds;
    double   duration_seconds;
    float    presentation_gain;
    double   tail_seconds;
} startup_intro_presentation_t;

#if USE_AVCODEC
void OGG_Play(void);
void OGG_Stop(void);
void OGG_Update(void);
void OGG_LoadTrackList(void);
void OGG_Init(void);
void OGG_Shutdown(void);
/* A live snd_restart (including the Windows default-output watcher) must move
 * the one-shot startup Intro to the replacement backend instead of consuming
 * it.  The client brackets backend teardown/reopen with these hooks; the
 * backend-shutdown seam preserves only an active Intro decoder and keeps
 * ordinary music's established restart behaviour. */
void OGG_SoundRestartBegan(void);
void OGG_SoundBackendShutdown(void);
void OGG_SoundRestartFinished(void);
void OGG_SoundRestartAbandoned(void);
void OGG_StartupIntroMapLoadBegan(void);
/* The player dismissed the Intro from the menu button.  Runs the same ramp a
 * map load runs - he asked for it to end, not to be cut off - and returns true
 * if there was an Intro to dismiss. */
bool OGG_StartupIntroUserDismiss(void);
void OGG_StartupIntroSoundUnavailable(void);
bool CL_StartupIntro_IsActive(void);
/* HF1 round 5: the Intro is playing, or it has not started yet only because
 * the sound backend (the 32-bit helper) is still starting.  Automatic music
 * waits while this is true. */
bool CL_StartupIntro_HoldsMusic(void);
/* HF1 round 5: music the player (or a musical preset) started explicitly
 * replaces an Intro that is still waiting for sound, as it replaces a
 * playing one. */
void OGG_StartupIntroPreemptPending(void);
bool CL_StartupIntro_GetPresentation(startup_intro_presentation_t *out);
/* Process-lifetime count of real PENDING -> ACTIVE decoder transitions. */
unsigned CL_StartupIntro_GetStartCount(void);
#else
#define OGG_Play()          (void)0
#define OGG_Stop()          (void)0
#define OGG_Update()        (void)0
#define OGG_LoadTrackList() (void)0
#define OGG_Init()          (void)0
#define OGG_Shutdown()      (void)0
#define OGG_SoundRestartBegan()              (void)0
#define OGG_SoundBackendShutdown()            OGG_Stop()
#define OGG_SoundRestartFinished()            (void)0
#define OGG_SoundRestartAbandoned()           (void)0
#define OGG_StartupIntroMapLoadBegan()    (void)0
#define OGG_StartupIntroUserDismiss()     (false)
#define OGG_StartupIntroSoundUnavailable() (void)0
#define CL_StartupIntro_IsActive() (false)
#define CL_StartupIntro_HoldsMusic() (false)
#define OGG_StartupIntroPreemptPending() (void)0
#define CL_StartupIntro_GetPresentation(out) (false)
#define CL_StartupIntro_GetStartCount() (0u)
#endif

extern vec3_t   listener_origin;
extern vec3_t   listener_forward;
extern vec3_t   listener_right;
extern vec3_t   listener_up;
extern int      listener_entnum;
