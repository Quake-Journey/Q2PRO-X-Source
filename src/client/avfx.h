/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

/*
 * Q2PRO-X Advanced Visual Effects (AVFX) Phase 1.
 *
 * Optional client-side atmospheric layer (rain / snow / ash / dust / mist),
 * with an optional storm/lightning/thunder event sub-layer for the rain
 * preset.  Emission is camera-local: rain uses RF_BEAM entities, the
 * other presets use particle_t.  Insertion is late in CL_AddEntities()
 * so gameplay temp entities, particles and demo-analytics overlays keep
 * priority.
 *
 * All AVFX cvars are CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL — they live in
 * the mod-local Q2PRO-X config during normal play and the demo_visual
 * config during .dm2 / .mvd2 playback.
 *
 * Default off.  Does not modify gl_bloom / gl_sharpen / gl_post_* /
 * usefog / gl_waterwarp.  Phase 1 audio is event-only (storm thunder
 * one-shots); continuous ambient loop beds are deferred to a future
 * patch per TZ §8.3.
 */

#include "shared/shared.h"

#if USE_CLIENT

void CL_AVFX_Init(void);
void CL_AVFX_RegisterSounds(void);
void CL_AVFX_RegisterModels(void);   /* TZ 2026-07-07 — cache stock ship MD2s once per map (inside R_BeginRegistration) */

/* TZ 2026-07-06 — global AVFX kill switch (CVAR_Q2PROXCFG_GLOBAL).
 * cl_avfx is mod-LOCAL; cl_avfx_global_disable forces AVFX effectively
 * off in every mod WITHOUT rewriting any per-mod cl_avfx value.  Every
 * AVFX emit/update/render/audio gate must consult CL_AVFX_MasterEnabled(). */
bool CL_AVFX_GlobalDisabled(void);   /* cl_avfx_global_disable && ->integer */
bool CL_AVFX_Configured(void);       /* raw saved request: cl_avfx && !GlobalDisabled() */
bool CL_AVFX_MapRuntimeEnabled(void);/* map is ACTIVATING or ACTIVE */
bool CL_AVFX_MasterEnabled(void);    /* configured && map-runtime enabled */

/* Map-owned AVFX lifecycle.  Passive model/sound handle registration remains
 * inside the engine registration window, but CPU/GPU preparation and every
 * emit/update/render/audio gate stay closed until the first valid server frame.
 * MapExit is idempotent and frees map-owned CPU/GPU state before BSP_Free. */
void CL_AVFX_MapLoadBegin(void);
void CL_AVFX_MapReady(void);
bool CL_AVFX_MapActivationPending(void);
void CL_AVFX_MapActivationBegin(void);
void CL_AVFX_MapActivationComplete(void);
void CL_AVFX_RendererReloadBegin(void);
void CL_AVFX_MapExit(void);
void CL_AVFX_SnowMaterialPrebuild(void);

/* Q2PRO-X 2026-08-22 — AVFX Preset Generator seams (TZ §5).  The generator
 * enumerates preset-owned cvars through the SAME collector as the custom
 * writer/schema dump, and its single post-apply reset is the SAME runtime
 * reset every preset cfg's `avfx_reset` performs. */
int  CL_AVFX_PresetOwnedCollect(cvar_t ***out);   /* Z_Free the array */
void CL_AVFX_RuntimeResetForGenerator(void);
void CL_AVFX_PresetRenderSnapshotForFixture(qhandle_t f);
bool CL_AVFX_MeteorImpactColorFixture(void);
bool CL_AVFX_CelestialColorFixture(void);
bool CL_AVFX_AudioEnabled(void);     /* effective AVFX root && cl_avfx_audio */
bool CL_AVFX_WorldEnabled(void);     /* effective AVFX root && cl_avfx_world */
/* Authoritative enhanced-water gate.  Renderer surface bits, shader feeders
 * and resource binding must agree on master + world + water. */
bool CL_AVFX_WaterEnabled(void);
/* One authoritative BSP sky-surface classifier for every AVFX family that
 * crosses the physical sky brush.  Besides SURF_SKY it accepts the legacy
 * map convention where only the final texture-path segment starts with
 * "sky". */
bool CL_AVFX_SurfaceIsSky(const csurface_t *surface);
bool CL_AVFX_DemoMpPolicyAllows(void); /* master + demo/mp policy, NO weather preset term */
bool CL_AVFX_CompetitiveActive(void);  /* real MP + cl_avfx_competitive_limit */
bool CL_AVFX_PuddlesEffectiveNow(void);   /* real effective puddle-cover state (mirror diag) */
bool CL_AVFX_SnowCoverEffectiveNow(void); /* real effective snow-cover state (mirror diag) */
void CL_AVFX_AddFrameVisuals(void);
void CL_AVFX_UpdateAudio(void);
/* Local cosmetic wildlife hit path. `weapon_group` is weapon_sound_group_t kept
 * as int here so the public AVFX header does not import the sound subsystem. */
void CL_AVFX_WildlifeWeaponPath(int weapon_group, const vec3_t start,
                                const vec3_t end, const vec3_t hit_dir);
/* Local explosive endpoint.  Unlike WeaponPath this is a spherical blast;
 * the weapon group selects the stock Quake II damage/radius profile. */
void CL_AVFX_WildlifeWeaponExplosion(int weapon_group, const vec3_t origin);

typedef enum {
    AVFX_CUSTOM_PRESET_MOD = 0,
    AVFX_CUSTOM_PRESET_GLOBAL,
    AVFX_CUSTOM_PRESET_MUSIC_MOD,
    AVFX_CUSTOM_PRESET_MUSIC_GLOBAL,
    AVFX_CUSTOM_PRESET_SCOPE_COUNT
} avfx_custom_preset_scope_t;

#define AVFX_CUSTOM_PRESET_REGULAR_SLOTS 12
#define AVFX_CUSTOM_PRESET_MUSIC_SLOTS    6

bool CL_AVFX_CustomPresetScopeIsGlobal(avfx_custom_preset_scope_t scope);
bool CL_AVFX_CustomPresetScopeIsMusical(avfx_custom_preset_scope_t scope);
int  CL_AVFX_CustomPresetSlotCount(avfx_custom_preset_scope_t scope);

const char *CL_AVFX_CustomPresetNameCvarScoped(avfx_custom_preset_scope_t scope,
                                               int slot);
const char *CL_AVFX_CustomPresetNameCvar(int slot); /* legacy mod-scope wrapper */
void CL_AVFX_RefreshCustomPresetNames(void);
void CL_AVFX_CommitCustomPresetNameScoped(avfx_custom_preset_scope_t scope,
                                          int slot, const char *name);
void CL_AVFX_CommitCustomPresetName(int slot, const char *name);

/* Q2PRO-X 2026-07-11 (M0) custom-preset overwrite-safety API.  The guided
 * Save buttons route through the UI request path (ui_avfx_save_custom), which
 * uses CL_AVFX_CustomPresetExists() to decide whether to open the overwrite
 * modal, then commits via CL_AVFX_SaveCustomPreset(slot, allow_overwrite).
 * The writer streams to a temp file and atomically renames/replaces, never
 * truncating the live target first. */
bool CL_AVFX_CustomPresetExists(int slot);
bool CL_AVFX_SaveCustomPreset(int slot, bool allow_overwrite);
bool CL_AVFX_CustomPresetDisplayName(int slot, char *out, size_t size);
bool CL_AVFX_CustomPresetExistsScoped(avfx_custom_preset_scope_t scope, int slot);
bool CL_AVFX_CustomPresetLoadableScoped(avfx_custom_preset_scope_t scope,
                                        int slot);
bool CL_AVFX_SaveCustomPresetScoped(avfx_custom_preset_scope_t scope, int slot,
                                    bool allow_overwrite);
bool CL_AVFX_SaveMusicCustomPresetScoped(avfx_custom_preset_scope_t scope,
                                         int slot, bool allow_overwrite,
                                         const char *promodj_url);
bool CL_AVFX_CustomPresetDisplayNameScoped(avfx_custom_preset_scope_t scope,
                                           int slot, char *out, size_t size);
bool CL_AVFX_CustomPresetMusicUrlScoped(avfx_custom_preset_scope_t scope,
                                        int slot, char *out, size_t size);
int  CL_AVFX_FindCustomPresetNameDuplicate(avfx_custom_preset_scope_t scope,
                                           int exclude_slot,
                                           const char *candidate);

/* M2.6 — adds client-only impact-meteor camera shake (pitch + roll
 * delta) to viewangles.  Walks the AVFX shake pool, applies a
 * distance-falloff damped envelope, clamps to shake_max cvar.
 * No-op when the pool is empty or the master toggle is off. */
void CL_AVFX_ApplyMeteorShake(vec3_t viewangles);
/* 2D-pass storm flash overlay — drawn from SCR_UpdateScreen so it
 * bypasses cl_blend / gl_polyblend / cl_add_blend gates that would
 * suppress a cl.refdef.screen_blend write.  Runs only while a
 * lightning event flash window is active (post-AddFrameVisuals
 * decision); silent otherwise. */
void CL_AVFX_DrawScreen(int hud_w, int hud_h);

/* Q2PRO-X Phase 2b2-B — fills the per-frame water-tint uniform
 * `out[0..3]` = (R, G, B, blend_strength).  When the AVFX water
 * effect is off (master toggle, profile = original, etc.) returns
 * blend_strength = 0 so the shader's mix() with the tint is a
 * no-op.  Called from the renderer's per-frame uniform setup so
 * cvar changes apply LIVE without vid_restart. */
void CL_AVFX_GetWaterTint(float out[4]);

/* Q2PRO-X Phase 2b2-C — fills the per-frame water-animation
 * params uniform `out[0..3]` =
 *   (ripple_amp_boost, specular_intensity,
 *    foam_intensity, quality_tier).
 * Returns all zero when the AVFX water effect is off so the
 * shader's wave / specular / foam additions are no-ops.  Called
 * from the renderer's per-frame uniform setup so cvar changes
 * apply LIVE without vid_restart. */
void CL_AVFX_GetWaterParams(float out[4]);

/* TZ 2026-06-19 — optional realistic-water mode (P1a).  Wanted = master + world
 * + water + cl_avfx_water_realistic; surf.c sets GLS_AVFX_WATER_REALISTIC only
 * then.  Feeders return all-zero when realistic is off so the variant degrades
 * to a no-op realistic layer over the enhanced water. */
bool CL_AVFX_WaterRealisticWanted(void);
void CL_AVFX_GetWaterRealisticFresnel(float out[4]);
void CL_AVFX_GetWaterRealisticWaves(float out[4]);

/* TZ 2026-06-19 P1b — depth coloration + shore foam (need the pre-water opaque
 * depth snapshot).  Wanted = realistic + (depth_color || shore_foam). */
bool CL_AVFX_WaterDepthFeaturesWanted(void);
void CL_AVFX_GetWaterDepthA(float out[4]);
void CL_AVFX_GetWaterDepthB(float out[4]);
void CL_AVFX_GetWaterDepthC(float out[4]);
void CL_AVFX_GetWaterDepthD(float out[4]);

/* P3 2026-06-08 — SP water<->lava liquid swap, renderer-facing visual hooks.
 * Declared here (not client.h) so the refresh module can call them without
 * pulling in client-only types; the client enum stays private to client.h.
 *
 * CL_Q2ProX_GetLiquidSwapShaderParams fills the legacy per-frame
 * u_avfx_liquid_swap uniform.  It intentionally returns all zero after
 * Bugs/67: water->lava is handled per-face by binding a real lava image and
 * dropping GLS_AVFX_WATER, because a global lava-mode would also hit
 * lava->water surfaces when both directions are enabled.
 *
 * CL_Q2ProX_LavaShouldRenderAsWater returns true when an eligible lava->water
 * swap (visuals on) is active, so surf.c routes real-lava warp surfaces through
 * the enhanced-water shader.  Both honour the demo/dm/coop gate. */
void CL_Q2ProX_GetLiquidSwapShaderParams(float out[4]);
bool CL_Q2ProX_LavaShouldRenderAsWater(void);
bool CL_Q2ProX_WaterShouldRenderAsLava(void);

/* Q2PRO-X Phase 2e-A — fills the per-frame sky-tint uniform
 * `out[0..3]` = (R, G, B, blend_strength).  Returns
 * blend_strength = 0 when the AVFX sky effect is off so the
 * shader's mix() with the tint is a no-op.  Called per-frame
 * from the renderer setup. */
void CL_AVFX_GetSkyTint(float out[4]);

/* Q2PRO-X Phase 2e-A — fills the per-frame sky-clouds uniform
 * `out[0..3]` = (intensity, speed, density_bias, lightning_flash).
 * `out[3]` = current lightning flash intensity (0..~0.6) used by
 * the cloud shader to brighten cloud layers in sync with the
 * existing screen-flash overlay — clouds light up when lightning
 * strikes, like real-world thunderstorm illumination.  Returns
 * intensity = 0 when AVFX sky / clouds disabled. */
void CL_AVFX_GetSkyClouds(float out[4]);

/* Q2PRO-X Phase 2e-B — fills the per-frame sky-fog uniform
 * `out[0..3]` = (R, G, B, alpha).  Drives a volumetric fog
 * gradient on sky surfaces — strongest near the horizon (low
 * v_dir.z) and below the cloud layer, fading toward zenith.
 * Returns alpha = 0 when AVFX sky / fog disabled. */
void CL_AVFX_GetSkyFog(float out[4]);

/* Q2PRO-X 2026-05-22 P1i-H1 — fills the per-frame sky-flash uniform
 * `out[0..3]` = (scalar 0..1, coverage 0.25..4.0, tint 0..1, effective
 * 0/1).  Drives the broad sheet-lightning sky brightening on
 * GLS_AVFX_SKY pixels.  Scalar source is the realistic-strike
 * envelope (strongest of `q2prox_strike_brightness` during bolt +
 * `q2prox_strike_bloom_factor × _afterglow` tail) or the legacy
 * `avfx_lightning_flash_ms/_peak` window when realistic mode is off.
 * Master cvar `cl_avfx_lightning_sky_flash` zeros everything.
 * Returns scalar = 0 when AVFX/storm/lightning effective state is off. */
void CL_AVFX_GetSkyFlash(float out[4]);

/* Q2PRO-X 2026-05-22 P1j-A — fills the per-frame celestial uniforms
 * (sun + moon) consumed by the AVFX sky fragment shader.
 *
 * `sun_dir`    = (world/sky dir.x, dir.y, dir.z, size_factor)
 * `sun_color`  = (R, G, B, final_brightness)  where final_brightness =
 *                horizon_fade × brightness × cloud_transmittance.
 *                final_brightness = 0 → shader disk pass is a no-op.
 * `moon_dir`   = (world/sky dir.x, dir.y, dir.z, size_factor)
 * `moon_phase` = (phase 0..1, final_brightness, sky_brightness_scalar,
 *                 dark_side_visibility)
 *                where final_brightness = horizon × brightness.
 *                sky_brightness_scalar controls how strongly the moon
 *                brightens the surrounding sky / local halo without
 *                changing the moon disk itself; 0 keeps the disk bright
 *                but leaves the sky dark, 1 preserves the accepted
 *                baseline.  Phase is applied by the sky shader as a disk
 *                terminator, not by dimming the whole brightness scalar.
 *                dark_side_visibility controls the unlit body's
 *                visibility; at 0 the unlit half and its star mask
 *                disappear, at non-zero values the visible dark body
 *                still occludes stars.
 *
 * Returns all zeros when `cl_avfx 0` or both `cl_avfx_sun 0` and
 * `cl_avfx_moon 0` (the shader disk pass becomes a no-op).  Cheap
 * CPU evaluation; no per-frame trace work. */
void CL_AVFX_GetCelestial(float sun_dir[4], float sun_color[4],
                          float moon_dir[4], float moon_phase[4]);
bool CL_AVFX_GetManualSunHourPreview(float *out_az, float *out_el);

/* P1j-A 2026-05-23 — cloud-occlusion strength for the sky shader's
 * screen/view-ray celestial disk path.  The cvars live in avfx.c, while
 * the refresh shader owns FOV/viewport packing, so this small feeder keeps
 * the two concerns separated.
 *   out[0] = sun cloud occlusion strength 0..1
 *   out[1] = moon cloud occlusion strength 0..1
 *   out[2..3] = reserved. */
void CL_AVFX_GetCelestialCloudOcclusion(float out[4]);

/* Q2PRO-X 2026-06-17 — local sun halo/glow controls for the sky shader.
 *   out[0] = halo radius multiplier 0..4 (0 = fully off)
 *   out[1] = halo brightness multiplier 0..5
 *   out[2] = halo opacity multiplier 0..1
 *   out[3] = reserved / enabled marker. */
void CL_AVFX_GetSunHaloParams(float out[4]);

/* Q2PRO-X 2026-06-16 — local moon halo controls for the sky shader.
 *   out[0] = halo radius multiplier 0..4 (0 = fully off)
 *   out[1] = halo brightness multiplier 0..5
 *   out[2] = halo opacity multiplier 0..1
 *   out[3] = phase-shape mask toggle, 1 = halo follows moon phase. */
void CL_AVFX_GetMoonHaloParams(float out[4]);

/* TZ 2026-06-23 — canonical moon RGB tint (cl_avfx_moon_color_r/g/b).
 *   out[0..2] = moon colour, default 0.78/0.86/1.00 (shader-identity);
 *   out[3]    = 1.0 (reserved/active). */
void CL_AVFX_GetMoonColor(float out[4]);
/* Moon disk detail controls:
 *   out[0] = cl_avfx_moon_phase_edge_rays, 0 default tightens the lit edge
 *            without blurring crater detail; 1 restores the textured ray
 *            fringe.
 *   out[1] = cl_avfx_moon_edge_smooth_inset, optional radius-fraction smoothing
 *            band near the limb / terminator; 0 default disables smoothing. */
void CL_AVFX_GetMoonDetail(float out[4]);
bool CL_AVFX_MoonEnabled(void);
bool CL_AVFX_MoonHDTextureEnabled(void);
bool CL_AVFX_MoonSmooth(void);   /* TZ 2026-07-06 — smooth (mip/aniso) vs sharp (GL_LINEAR) moon disk texture; default on */
bool CL_AVFX_EarthSmooth(void);  /* TZ 2026-07-06 — smooth (mip/aniso) vs sharp (GL_LINEAR) earth disk texture; default on */

/* TZ 2026-07-06 — Earth celestial body feeders (mirror the Moon feeders) +
 * Moon/Earth body-surface rotation. Filled into the sky UBO in shader_setup_3d. */
void CL_AVFX_GetEarth(float earth_dir[4], float earth_phase[4]);
void CL_AVFX_GetEarthHaloParams(float out[4]);
void CL_AVFX_GetEarthColor(float out[4]);
void CL_AVFX_GetEarthDetail(float out[4]);
int  CL_AVFX_EarthHDTextureLevel(void);   /* 0=4K, 1=8K, 2=16K */
bool CL_AVFX_EarthEnabled(void);
void CL_AVFX_GetMoonRotation(float out[4]);
void CL_AVFX_GetEarthRotation(float out[4]);
/* Stable visual cloud transmittance for the dedicated puddle/water celestial
 * reflection pass: x=Earth, y=Moon, z=Sun, w=reserved. */
void CL_AVFX_GetCelestialReflectionTransmittance(const float earth_dir[4], float out[4]);

/* ------------------------------------------------------------------
 * TZ 2026-07-15 — AVFX Black Hole (BACKGROUND_LENS_BODY)
 * ------------------------------------------------------------------
 * ONE immutable per-frame descriptor is the sole authority for the effective
 * black-hole state.  Main sky, the dedicated stars pass, bloom, the optional
 * god-rays source and EVERY reflection consumer (puddle / BSP water / mirror)
 * read this same struct.  No consumer may rebuild size, direction, orientation,
 * animation phase or colors from raw cvars — that is exactly how the accepted
 * celestial bodies grew their per-consumer occlusion copies (Bugs/86-89).
 *
 * DEPTH ROLE (binding, TZ 0.1): farther than Sun/Earth/Moon and every ordinary
 * present/future celestial body, nearer than stars / Milky Way / deep space.
 * The black hole therefore LENSES ONLY the deep background, and is itself
 * covered by ordinary bodies, sky objects and clouds.  It must NEVER be added
 * to the aggregate opaque-body cover used by direct Sun / Sun bloom / volfog /
 * screen-space god rays — those live in FRONT of it. */
typedef struct avfx_black_hole_desc_s {
    float direction[3];        /* unit sky direction (world/sky space, camera-independent) */
    float angular_size;        /* effective size multiplier (cl_avfx_blackhole_size) */
    float disk_orientation[9]; /* row-major 3x3 disk frame incl. live precession */

    float lens_strength;       /* 0..3 */
    float lens_radius;         /* shadow radii */
    float lens_falloff;
    float shadow_radius;       /* shadow radii */
    float shadow_softness;     /* analytic limb AA */

    float photon_ring[4];      /* x=enabled, y=radius, z=width, w=brightness */
    float disk_geometry[4];    /* x=enabled, y=inner_r, z=outer_r (clamped >= inner+eps), w=thickness */
    float disk_material[4];    /* x=opacity, y=brightness, z=density, w=radial_falloff */
    float disk_animation[4];   /* x=rotation_speed, y=speed_variation, z=turbulence, w=doppler_strength (0 = off) */
    float stream_shape[4];     /* x=enabled, y=density, z=width, w=length */
    float stream_animation[4]; /* x=speed, y=speed_variation, z=contrast, w=reserved */
    float jet_shape[4];        /* x=enabled, y=length, z=width, w=density */
    float jet_animation[4];    /* x=speed, y=turbulence, z=pulse, w=brightness */

    float inner_color[4];      /* rgb 0..2, a = unused */
    float outer_color[4];
    float stream_color[4];
    float photon_color[4];
    float jet_color[4];
    float shadow_color[4];

    float noise[4];            /* x=noise_scale, y=detail amplitude, z=seed, w=animation_time (seconds) */
    float post[4];             /* x=brightness, y=emissive_peak, z=bloom_strength (0 = off), w=godrays_strength (0 = off) */
    float cloud_occlusion;     /* 0..1 */

    int   quality_requested;   /* 0 Low .. 3 Ultra as requested by the user */
    int   quality_effective;   /* after a REAL backend capability/resource check */
    int   aa_requested;        /* 0 Off, 1 Analytic, 2 = 2x, 3 = 4x */
    int   aa_effective;
    int   render_scale;        /* 0 Auto, 1 0.50x, 2 0.75x, 3 1.00x */
    int   temporal_stability;  /* 0/1 */
    int   debug;               /* cl_avfx_blackhole_debug: bit flags, 0 = off.
                                * Gates the renderer's readback probes, which are
                                * GPU->CPU sync points and must cost NOTHING unless
                                * someone is actually diagnosing. */
    int   present;             /* 1 = the object exists this frame and must be rendered */
    unsigned generation;       /* bumps when anything that invalidates the cached field changes */
} avfx_black_hole_desc_t;

/* Cheap gate: true when the black hole may do ANY work this frame.  Gates on the
 * AVFX MASTER (not just its own cvar) per the no-work-when-master-off rule. */
bool CL_AVFX_BlackHoleWanted(void);

/* Resolve the immutable descriptor for this frame.  Returns false and leaves
 * *out zeroed (present = 0) when the black hole is not wanted.  Idempotent and
 * side-effect free: never writes cvars, never advances animation state. */
bool CL_AVFX_GetBlackHole(avfx_black_hole_desc_t *out);

/* Stable far-sky transmittance at the Black-Hole layer.  Combines the same
 * legacy and volumetric cloud fields that cover the accepted Black Hole, using
 * its cloud-occlusion control.  Capture samples this once per client frame and
 * blends toward it as an object recedes; atmosphere may hide an object but
 * never owns its lifecycle. */
float CL_AVFX_BlackHoleFarSkyTransmittance(const float direction[3]);

/* TZ 2026-06-24 — AVFX surface-style indices for the shader UBO.
 *   out[0] = BSP water style (0..12, 0 = Standard/no-op);
 *   out[1] = AVFX puddle style (0..12, 0 = Standard/no-op); out[2..3] = 0. */
void CL_AVFX_GetSurfaceStyle(float out[4]);

/* TZ 2026-06-24 — water / puddle style motion speed multipliers (0.1..10, default 1).
 *   out[0] = water speed; out[1] = puddle speed; out[2..3] = 0. */
void CL_AVFX_GetSurfaceStyleSpeed(float out[4]);

/* TZ 2026-06-27 — reflection distortion (liquid-warp) for the UBO.
 *   out[0] = puddle effective (cl_avfx_rain_puddle_reflection_distort * puddle speed),
 *   out[1] = water  effective (cl_avfx_water_reflection_distort * water speed), [2..3]=0. */
void CL_AVFX_GetReflectionDistort(float out[4]);

/* TZ 2026-06-27 — reflection distortion ANIMATION SPEED (ripple rate, decoupled from
 * surface scroll).  out[0]=puddle speed, out[1]=water speed (0..10, default 1). */
void CL_AVFX_GetReflectionDistortSpeed(float out[4]);

/* TZ 2026-06-24 — scene-aware reflection (SSR).  Wanted gate + strengths.
 *   GetSceneReflect: out[0]=puddle strength, out[1]=water strength, out[2..3]=0. */
bool CL_AVFX_SceneReflectWanted(void);
void CL_AVFX_GetSceneReflect(float out[4]);
/* TZ 2026-06-26 (phase 2) — water-only scene-reflection gate (opaque-water SSR keepalive). */
bool CL_AVFX_WaterSceneReflectWanted(void);

/* TZ 2026-06-24 (Codex phase 2) — planar MODEL reflection.  Wanted gate + strength.
 *   GetModelReflect: out[0]=strength; out[1..3] filled by the renderer. */
bool CL_AVFX_ModelReflectWanted(void);
void CL_AVFX_GetModelReflect(float out[4]);
/* Earth/Moon puddle/water reflections are disabled pending a real
 * occlusion-capable implementation; the feeder keeps this UBO lane neutral. */
void CL_AVFX_GetCelestialReflect(float out[4]);

/* Receiver bits shared by celestial/consumption reflection gates.  PUDDLES and
 * WATER are returned by CL_AVFX_PlanetReflectionWanted for the late BSP-masked
 * wet composite.  MIRRORS is reserved for Package-2's planar-capture mask and is
 * never a late planet-composite receiver. */
enum {
    AVFX_PLANET_REFLECT_PUDDLES = 1,
    AVFX_PLANET_REFLECT_WATER   = 2,
    AVFX_PLANET_REFLECT_MIRRORS = 4
};
int  CL_AVFX_PlanetReflectionWanted(void);
/* Planet reflection look controls: [0]=strength, [1]=distort amount, [2]=distort speed.
 * ...Params = puddle receivers; ...WaterPlanetReflectionParams = BSP water receivers
 * (own water sliders, independent of the water MODEL-reflection categories). */
void CL_AVFX_GetPlanetReflectionParams(float out[4]);
void CL_AVFX_GetWaterPlanetReflectionParams(float out[4]);

/* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — refresh-facing gate for the
 * named grass shader prewarm.  True = the effective master + both Surface
 * Objects masters + demo/mp policy allow grass (the "configured" superset used
 * during the ca_loading prewarm window; a subset of it drives the runtime
 * draw).  Refresh (src/refresh/avfx_grass.c) uses this to skip grass prewarm in
 * default Auto policy when grass is off.  Implemented in avfx_surface_objects.c. */
bool CL_AVFX_GrassPrewarmWanted(void);

/* EGL loading-only steady-state prediction scope.  The renderer brackets only
 * its scene-FBO layout query with this; normal loading/gameplay emission keeps
 * the strict ca_active gate. */
void CL_AVFX_SetConfiguredPrewarmScope(bool active);

/* TZ 2026-06-26 (phase 2) — in-scene MODEL reflection on BSP water.  Wanted gate
 * + strength (out[0]=strength).  Parent + per-category gates all default OFF. */
bool CL_AVFX_WaterModelReflectWanted(void);
void CL_AVFX_GetWaterModelReflect(float out[4]);

/* Five real water-object-reflection profiles.  Extra (4) is the accepted full
 * path.  Lower tiers add water-only distance/population/receiver LOD without
 * changing the direct scene or puddle/mirror reflections. */
int         CL_AVFX_WaterReflectQualityTier(void);
const char *CL_AVFX_WaterReflectQualityName(void);
float       CL_AVFX_GetWaterReflectQualityFactor(const vec3_t world_pos,
                                                  bool sky_object);
int         CL_AVFX_WaterReflectQualityInstanceLimit(int count);
int         CL_AVFX_WaterReflectPlanetReceiverLimit(void);

/* TZ 2026-06-24 (SSR/reflection §132-148) — distance-LOD factor for in-scene
 * MODEL reflections.  Returns 1.0 when `cl_avfx_render_lod 0` (byte-identical
 * accepted look), else the standard AVFX fade: 1 for dist <= lod_wu*0.70,
 * linear 1->0 to lod_wu, 0 beyond.  `world_pos` is the reflected model's world
 * position; distance is measured to `cl.refdef.vieworg`.  The renderer
 * multiplies its reflection alpha by this and culls the candidate (skips the
 * mirror draw) when the factor is ~0. */
float CL_AVFX_GetReflectLodFactor(const vec3_t world_pos);

/* TZ 2026-07-02 — vertical wall snow smear.  An OPTIONAL, default-off snow layer
 * that lightly clings up static BSP walls from an adjacent snow-covered floor
 * receiver along a shared BSP edge.  Additive and isolated: never touches the
 * receiver / spill / continuity material lists, never runs on movers, liquids,
 * sky/warp/trans/nodraw faces or no-contact lethal voids, and is gated on the
 * snow-material master + `cl_avfx_snow_wall_smear`.  The renderer consumes the
 * per-wall-face records; contact callers consult the scalar query below. */
typedef struct {
    int    face_index;       /* vertical wall BSP face (index into cl.bsp->faces) */
    vec3_t origin;           /* midpoint of the shared (seed) lower edge */
    vec3_t edge_axis;        /* unit, along the shared floor/wall base edge */
    vec3_t up_axis;          /* unit, up the wall plane (+Z oriented) */
    vec3_t wall_normal;      /* effective (PLANEBACK-flipped) wall face normal */
    float  along_min;        /* seed span min along edge_axis, relative to origin */
    float  along_max;        /* seed span max along edge_axis, relative to origin */
    float  seed;             /* source floor visible-snow amount 0..1 (max over seeds) */
    /* Wall FACE bounding box in wall-local coords (relative to origin) — the renderer
     * fades the smear to zero BEFORE these edges so it is never hard-clipped by the
     * BSP face polygon (the top/side clip the PO flagged in Bugs/80). */
    float  face_up_hi;       /* max up over the face verts (face top height) */
    float  face_along_lo;    /* min along over the face verts (face left edge) */
    float  face_along_hi;    /* max along over the face verts (face right edge) */
} avfx_wall_smear_t;

/* Renderer-facing accessor: returns the wall-smear record count (0 = disabled /
 * underwater / receivers off) and points `*out` at internal storage valid until
 * the next rebuild.  Additive; never perturbs the receiver/material accessors. */
int   CL_AVFX_GetWallSmearRecords(const avfx_wall_smear_t **out);

/* Central wall/face-plane snow query for contact callers (weapon/etc.).  Returns
 * a 0..1 wall-smear snow amount at `pos` (already LOD-faded), or 0 outside the
 * smear band / in a no-contact void / when disabled.  `CL_AVFX_WallSmearAmountAt`
 * also reports the matched wall normal in `out_normal` (may be NULL).
 * `CL_AVFX_QueryWallSmearAt` validates against a supplied `impact_normal` (and an
 * optional BSP face index, currently advisory).  These never down-resolve to a
 * floor: they keep the REAL wall point + normal, so contacts on walls are honest. */
float CL_AVFX_WallSmearAmountAt(const vec3_t pos, vec3_t out_normal);
float CL_AVFX_QueryWallSmearAt(const vec3_t pos, const vec3_t impact_normal, int face_index);

/* Wall-smear weapon IMPACT imprints.  A wall hit records a world point + per-weapon
 * radius; the wall material shader darkens the snow near these points (a dark
 * "browned/melted" imprint ON the wall surface — NOT a floor-oriented overlay decal,
 * which floats/flickers on a vertical wall).  The accessor returns the active count
 * and points `*out_vec4` at packed vec4s (xyz = world pos, w = effective radius). */
#define AVFX_WALL_IMPACT_MAX 8
int CL_AVFX_GetWallImpacts(const float **out_vec4);

/* P1j-B 2026-05-23 — shared celestial lighting state, populated each
 * frame by `CL_AVFX_GetCelestial` (idempotent cache).  This is the
 * cross-system handoff struct.  Lightning (P1i) and god rays (P1j-C)
 * will consume it later without reimplementing direction / altitude /
 * cloud math.  When `active == false`, every consumer must early-out
 * to its identity behavior — no scene lighting / no rays / no
 * lightning ambient modulation. */
typedef struct {
    bool    active;                /* false = celestial lighting fully off (master cvar or both bodies disabled) */
    float   sky_exposure;          /* 0..1 smoothed view-side outdoor gate (1 = open sky visible) */
    float   ambient_darkness;      /* 0..1, 1 = full night (for lightning later) */

    float   sun_dir[3];            /* stable world/sky direction; matches u_avfx_sun_dir.xyz */
    float   sun_tint[3];           /* final lighting tint (warm at horizon, neutral at apex) */
    float   sun_illuminance;       /* scalar after altitude × cloud_T × user brightness */
    float   sun_altitude_t;        /* 0 horizon/night .. 1 apex */
    float   sun_cloud_t;           /* smoothed 0..1 transmittance (NOT the diagnostic hash) */

    float   moon_dir[3];           /* stable world/sky direction; matches u_avfx_moon_dir.xyz */
    float   moon_tint[3];          /* final lighting tint (cool blue-white) */
    float   moon_illuminance;      /* scalar after altitude × phase × cloud_T × user brightness */
    float   moon_altitude_t;       /* 0 horizon/night .. 1 apex */
    float   moon_cloud_t;          /* smoothed 0..1 transmittance */
    float   moon_phase;            /* 0..1 phase (terminator illumination — same as u_avfx_moon_phase.x) */

    /* P1j-B 2026-05-23 — separate altitude / illuminance curves for the
     * SKY-procedural pass.  PO 2026-05-23 spec: the sky needs to start
     * brightening BEFORE the sun is high enough to light the world (so
     * "dawn glow" happens while the level is still dark), and reach
     * full brightness around noon.  The world lighting curve stays
     * conservative — level only brightens when sun is meaningfully
     * above the horizon. */
    float   sun_sky_altitude_t;
    float   sun_sky_illuminance;
    float   moon_sky_altitude_t;
    float   moon_sky_illuminance;

    /* TZ 2026-06-09 — sun/moon DISK SIZE now also scales scene lighting
     * (not just the visible disk).  Normalized to the accepted default
     * sizes so the default look is unchanged: factor == 1.0 at
     * cl_avfx_sun_size 0.55 / cl_avfx_moon_size 1.95.  Area ~ diameter^2,
     * bounded [0.05, 4.0] so cinematic large disks don't white-sheet the
     * level.  Already folded into sun/moon (sky_)illuminance above — these
     * fields are exposed for diagnostics and future HDR peak-lighting. */
    float   sun_size_light_factor;
    float   moon_size_light_factor;

    /* Pre-computed entity ambient delta — added to entity colour by
     * `GL_LightPoint` after dynamic-light contribution.  Zero when
     * the entity-lighting masters are off so the renderer hot-path
     * does a single non-branchless vector-add and short-circuits
     * elsewhere.  This avoids the renderer reaching into AVFX
     * cvars directly. */
    float   entity_delta_rgb[3];
} cl_avfx_celestial_lighting_t;

void CL_AVFX_GetCelestialLighting(cl_avfx_celestial_lighting_t *out);

/* P1j-B 2026-05-23 — view-side outdoor gate feed.  The refresh module
 * calls this once per 3D refdef setup with the most recently observed
 * `skyfaces` count (the count of sky polygons that contributed to the
 * previous frame's draw).  AVFX one-pole low-pass filters the signal
 * to produce `sky_exposure` over ~300 ms so indoor↔outdoor transitions
 * do not pop. */
void CL_AVFX_ObserveSkyVisibility(int sky_faces_count);

/* P1j-B 2026-05-23 — world surface lighting multiplier uniform feeder.
 * Returns `(r, g, b, strength)`.  When celestial lighting is off OR
 * the master AVFX cvar is off, returns `(1, 1, 1, 0)` so the world
 * fragment shader multiply collapses to identity.  Otherwise the .rgb
 * is the combined sun+moon tint times final illuminance, gated by
 * sky_exposure and the per-cvar world_light scale; .w = active flag
 * for the shader to use in branchless conditionals. */
void CL_AVFX_GetCelestialWorldUniform(float out[4]);

/* P1j-B 2026-05-23 — sky-pixel multiplier for opt-in procedural sky
 * brightness.  Identity (1,1,1,0) when `cl_avfx_sky_procedural_brightness`
 * is 0 (default).  When 1, returns a sky_mul that bottoms near zero
 * at night (no sun + no moon = sky black) and matches baseline
 * brightness when sun is high.  See feeder header in avfx.c. */
void CL_AVFX_GetCelestialSkyUniform(float out[4]);

/* P1j-B Snow Celestial Lighting 2026-05-23 — snow surfaces, 3D
 * snowflakes, ordinary snow particles, and snow caps/field/volume
 * overlays consume this to react to the accepted P1j-B celestial
 * state.  Output packed as:
 *   out[0..2] = snow RGB multiplier (vec3, max 1.0; min `base × cold_color`)
 *   out[3]    = glitter / sparkle scalar (0..1)
 * Returns identity (1,1,1,1) when:
 *   - master `cl_avfx` is off,
 *   - `cl_avfx_snow_celestial_lighting` is off,
 *   - celestial lighting struct is inactive (both sun/moon disabled).
 *
 * Identity means every consumer multiplier collapses to a no-op so
 * legacy snow visuals stay unchanged when the feature is disabled. */
void CL_AVFX_GetSnowCelestialLighting(float out[4]);
/* Surface Objects / grass uses the same sun/moon/cloud state as snow, with
 * independent grass cvars and a neutral green night tint. */
void CL_AVFX_GetGrassCelestialLighting(float out[4]);
void CL_AVFX_GetSurfaceObjectCelestialLighting(float out[4], const float tuning[4]);
/* TZ 2026-06-20 — generic AVFX lit-particle (ash/dust/mist) celestial
 * multiplier; snow brightness/tint response without the cold-blue night tint. */
void CL_AVFX_GetParticleCelestialLighting(float out[4]);
/* TZ 2026-06-20 — SnowGlobe fractal 3D snowflake atlas: per-frame UBO feeder
 * (grid, forms, _, enabled) + renderer-facing cvar getters (atlas build).
 * enabled = 0 when the optional mode is off so the snow shader keeps the
 * legacy round-particle sample. */
void CL_AVFX_GetSnowFractal(float out[4]);
int  CL_AVFX_GetSnowFractalEnabled(void);
int  CL_AVFX_GetSnowFractalForms(void);
int  CL_AVFX_GetSnowFractalTile(void);
/* 2026-06-11 — reset the celestial / cloud low-pass smoothers to safe
 * clear-sky defaults on a renderer restart (vid_restart keeps the same
 * map/servercount, so the normal map-change reset does not fire).  Called
 * from CL_RestartRefresh; not HDR-specific.  Fixes black snow after
 * vid_restart (PO Bugs/66). */
void CL_AVFX_RendererRestarted(const char *reason);
/* Drop captured transient sky-object events when the client timeline is cleared
 * (notably demo seek/disconnect), while preserving ordinary FREE pool events. */
void CL_AVFX_ClearTransientTimeline(const char *reason);
/* TZ 2026-05-28 — snow flashlight surface response (anti-washout).
 * Packs (response, gain, soft_knee, white_preserve) for the snow
 * material branch.  Identity (0,0,0,0) = legacy behavior. */
void CL_AVFX_GetSnowFlashlightParams(float out[4]);
/* TZ 2026-06-02 — snow existing-light headroom: (headroom_response,
 * luma_ceiling, detail_preserve, active).  All-zero = no headroom term. */
void CL_AVFX_GetSnowFlashlightHeadroom(float out[4]);

/* P1j-B3.1 2026-05-29 — AVFX celestial stars catalog uniform feeder.
 * Fills `params` (master/brightness/size/active_count), `fade`
 * (cloud_occlusion/day_visibility/moon_visibility/procedural_density)
 * and the `dir_mag`/`color` slot arrays.  Identity-zero in `params.x`
 * collapses the shader star block to no-op so the off-state cost is
 * one uniform read + one branch.  Catalog is built once on first call
 * and reused; per-frame work is just the celestial-state-driven fade
 * scalars + slot copy. */
void CL_AVFX_GetStarsParams(float out_params[4],
                            float out_fade[4],
                            float out_dir_mag[256][4],
                            float out_color[256][4]);

/* P1j-B3.2 2026-05-29 — AVFX Milky Way band uniform feeder.  Fills
 * `params` (master / brightness / width / contrast) + galactic-north-
 * pole + galactic-centre unit directions (CPU-precomputed once).
 * Identity-zero in `params.x` collapses the GLS_AVFX_SKY Milky Way
 * block to a single-branch no-op. */
void CL_AVFX_GetMilkyWayParams(float out_params[4],
                               float out_pole[4],
                               float out_centre[4]);

/* P1j-B3.2 2026-05-29 — AVFX planets (Venus + Mars) uniform feeder.
 * Fixed sky positions for first pass — no ephemeris.  Separate UBO
 * arrays from the catalog so planet rendering can have its own
 * intensity / twinkle math. */
void CL_AVFX_GetPlanetsParams(float out_params[4],
                              float out_dir_mag[5][4],
                              float out_color[5][4]);

/* Q2PRO-X 2026-06-19 — local forced glow controls for planet bloom.
 *   out[0] = glow radius multiplier 0..4 (0 = no planet glow)
 *   out[1] = glow brightness multiplier 0..5
 *   out[2] = glow opacity multiplier 0..1
 *   out[3] = reserved. */
void CL_AVFX_GetPlanetsGlowParams(float out[4]);

/* P1j-B3.3 2026-05-29 — AVFX constellation lines uniform feeder.
 * Fills `params` (master/alpha/count/reserved) and 32 segment endpoint
 * unit-direction slots resolved from the catalog by name at boot.
 * Identity-zero in `params.x` collapses the shader block to a single-
 * branch no-op. */
void CL_AVFX_GetConstellationParams(float out_params[4],
                                    float out_seg_a[32][4],
                                    float out_seg_b[32][4]);

/* P1j-B3.4 2026-05-29 — AVFX stars + planets forced bloom uniform feeder.
 * Fills `params` (master / intensity / threshold / reserved).  Identity-
 * zero in `params.x` collapses the shader bloom contribution to no-op.
 * Codex Q-S9 direction: star-pixel-only bloom; only catalog stars +
 * Venus/Mars contribute; procedural background + Milky Way do NOT bloom. */
void CL_AVFX_GetStarsBloomParams(float out_params[4]);

/* TZ 2026-06-20 — per-type control for whether stars may emit screen-space
 * God Rays streaks.  Defaults are OFF: stars remain visible, but the scene
 * source sampled by the radial blur stays star-free for those types. */
int CL_AVFX_GetStarsRealGodrays(void);
int CL_AVFX_GetStarsBgGodrays(void);

/* P1j-B Water Celestial Lighting 2026-05-23 — water (BSP) + AVFX
 * puddles + runoff streams + flow sheets + foam bubbles + puddle
 * rings consume this to react to the accepted P1j-B celestial state.
 *   out[0..2] = water RGB multiplier (vec3, max 1.0; min `base × cold_color`)
 *   out[3]    = specular / foam scalar (0..1) for CPU-only highlight
 *               paths that don't receive the shader's final RGB multiply
 * Returns identity (1,1,1,1) when:
 *   - master `cl_avfx` is off,
 *   - `cl_avfx_water_celestial_lighting` is off,
 *   - celestial lighting struct is inactive (both sun/moon disabled).
 *
 * Codex Q-W3..W5 binding: for CPU long-lived effects (rings, runoff,
 * flow, foam bubbles) this multiplier MUST be applied at render-submit
 * time, NOT permanently baked at spawn, so live time-of-day changes
 * update existing decorations. */
void CL_AVFX_GetWaterCelestialLighting(float out[4]);

/* P1j-B Lightning Local Surface Illumination 2026-05-23 — bounded
 * per-strike local light source list consumed by snow/water celestial
 * paths so dimmed materials brighten toward zenith daylight around
 * lightning impacts.  Visual-only — does NOT change lightning damage.
 *
 * `CL_AVFX_RefreshLightningLocalLights` — rebuild the source list from
 * the realistic strike pool.  Idempotent within a frame.  Called once
 * per frame from `shader_setup_3d` (before UBO setup) and defensively
 * auto-called by the UBO feeder / CPU helper if not yet refreshed
 * this tick (Codex implementation note: prevents one-frame stale).
 *
 * `CL_AVFX_GetLightningLocalLightsUBO` — fills two parallel vec4
 * arrays + a single meta vec4 (.x = count as float, .y = falloff cvar).
 * Std140-friendly; no raw int packing.
 *
 * `CL_AVFX_GetLightningLocalSurfaceBoost` — returns 0..1 boost at the
 * given world point for CPU emitters (rings / foam / dust / splashes /
 * runoff / etc.).  Same formula as the shader path. */
void CL_AVFX_RefreshLightningLocalLights(void);
void CL_AVFX_GetLightningLocalLightsUBO(vec4_t out_origins[8],
                                       vec4_t out_strength[8],
                                       vec4_t out_meta);
float CL_AVFX_GetLightningLocalSurfaceBoost(const vec3_t world_origin);

/* AVFX Player Flashlight 2026-05-24 — opt-in client-side cone light.
 * `CL_AVFX_RefreshFlashlight` rebuilds the local-view source from
 * `cl.refdef.vieworg` + view forward, applies battery / flicker
 * envelopes, and writes per-frame diagnostic cache.  Idempotent within
 * a frame.  `CL_AVFX_GetFlashlightUBO` fills three vec4 fields + a
 * softness extras vec4.  `CL_AVFX_GetFlashlightSurfaceBoost` returns
 * 0..1 boost at the given world point — used by CPU emitters that do
 * not go through the UBO shader path. */
void  CL_AVFX_RefreshFlashlight(void);
void  CL_AVFX_GetFlashlightUBO(vec4_t out_origin_range,
                               vec4_t out_dir_cone,
                               vec4_t out_color_intensity,
                               vec4_t out_softness_extras);
float CL_AVFX_GetFlashlightSurfaceBoost(const vec3_t world_origin);
void  CL_AVFX_AddFlashlightEntityLight(const vec3_t world_origin, vec3_t color);

/* TZ #1 v3 2026-05-27 — CPU-side engine-dlight contribution for AVFX
 * particle paths.  Returns scalar boost 0..1 + RGB color of dominant
 * contributor so blaster / BFG / rocket dlights tint nearby snowflakes
 * / raindrops / runoff dots the same way they tint solid surfaces via
 * the lightmap.  `color_out` may be NULL when the caller only needs
 * the scalar (e.g., celestial anti-dim path).  Off-state: gl_dynamic
 * 0 / no dlights / out of range → return 0.0 with color_out cleared. */
float CL_AVFX_GetDlightParticleBoost(const vec3_t world_origin, vec3_t color_out);

/* TZ #1 v3 hotfix 2026-05-27 — predicate used by the renderer's engine-
 * dlight UBO populator and the CPU particle helper to skip the dlight
 * that `avfx_emit_flashlight_dlight` injects at the camera each frame.
 * Returns true iff the given world origin matches the flashlight's own
 * dlight (within 8 wu) for the current frame.  Skipping it prevents the
 * flashlight from double-contributing to AVFX material / particle paths
 * (which already get flashlight via `q2prox_avfx_flashlight_boost`). */
bool CL_AVFX_IsFlashlightDlight(const vec3_t dl_origin);

/* AVFX Player Flashlight Dynamic GPU Shadows 2026-05-24 — public API
 * for the renderer.  Refresh writes the per-frame VP + bounded caster
 * list (max Q2PROX_AVFX_FLASHLIGHT_SHADOW_MAX_CASTERS = 64).
 *
 * - `CL_AVFX_RefreshFlashlightShadows`   — refresh state for this frame
 * - `CL_AVFX_GetFlashlightShadowsActive` — true iff caster pass should run
 * - `CL_AVFX_GetFlashlightShadowsVP`     — column-major mat4 (16 floats)
 * - `CL_AVFX_GetFlashlightShadowsMeta`   — vec4 (active/strength/softness/bias)
 * - `CL_AVFX_GetFlashlightShadowCasters` — out array of parse_idx values
 * - `CL_AVFX_FlashlightShadowEntityAccepted` — per-draw filter (renderer)
 * - `CL_AVFX_SetFlashlightShadowFBOStatus`   — renderer reports FBO health
 * - `CL_AVFX_RecordFlashlightShadowFrameStats` — diagnostic feedback
 * - `CL_AVFX_GetFlashlightShadowsRequestedResolution` — read by FBO build */
struct model_s;
struct entity_s;
void  CL_AVFX_RefreshFlashlightShadows(void);
bool  CL_AVFX_GetFlashlightShadowsActive(void);
void  CL_AVFX_GetFlashlightShadowsVP(float out_mat[16]);
void  CL_AVFX_GetFlashlightShadowsMeta(vec4_t out_meta);
void  CL_AVFX_GetFlashlightShadowsMeta2(vec4_t out_meta2);
void  CL_AVFX_GetFlashlightShadowSpheresUBO(vec4_t out_spheres[16], vec4_t out_meta);
int   CL_AVFX_GetFlashlightShadowCasters(const int **out_indices);
bool  CL_AVFX_FlashlightShadowEntityAccepted(const struct entity_s *ent, const struct model_s *model);
void  CL_AVFX_SetFlashlightShadowFBOStatus(bool fbo_ok, int effective_resolution);
void  CL_AVFX_RecordFlashlightShadowFrameStats(int draws, int pcf_taps);
void  CL_AVFX_RecordFlashlightShadowDrawCounts(int draws, int meshes);
int   CL_AVFX_GetFlashlightShadowDebug(void);
void  CL_AVFX_RecordFlashlightShadowMapStats(int samples, int nonwhite,
                                             float min_depth, float max_depth);
int   CL_AVFX_GetFlashlightShadowsRequestedResolution(void);

/* P1j-C 2026-05-23 — AVFX celestial god rays / sun shafts uniform
 * feeder.  Packs the per-frame god-rays params into two vec4s:
 *   out[0..3] = (sun_screen.x, sun_screen.y, density, weight)
 *   out[4..7] = (decay, exposure, intensity_smoothed, samples_f)
 *
 * Returns all zeros when god rays are disabled or invisible (master
 * cvar off, sun behind camera, off-screen too far, below horizon,
 * fully clouded, or the LP-smoothed intensity hasn't crossed the
 * visible threshold).  The shader radial-blur branch in
 * `GLS_BLOOM_OUTPUT` is gated on `intensity_smoothed > 0.001` so
 * disabled cost is one extra `if`.
 *
 * Refresh-side hook `R_AvfxGodRays_RefreshActiveKeepalive(void)` is
 * called once per 3D frame BEFORE the FBO rebuild decision; that's
 * where the AVFX side recomputes screen projection, visibility
 * factors, the LP-filtered intensity, and calls back into
 * `R_AvfxGodRays_SetActiveKeepalive(bool)` so the refresh FBO alloc
 * pool keeps the scene + blur ping-pong textures alive even at
 * `gl_bloom 0`. */
void CL_AVFX_GetGodRaysParams(float out[12]);   /* D4-D: out[8..11] = cloud-beam (intensity[0=off], gap_power, presence, softness) */
void CL_AVFX_GetVolcloudsSunbeams(float out[8]); /* D4-D-SKY: p0(strength,gap_power,presence,softness) + p1(hg_g,air_haze,lane,reserved) */
void CL_AVFX_GetGodRaysSky(float out[8]); /* view-stable base sky brightness: p0(base_sky_strength,radial_accent_mul,phase_floor,_) + p1(air_haze,sun_phase_g,max_add,_) */

/* P1j-D1 2026-05-25 — AVFX volumetric fog / mist uniform feeder.
 *
 * Returns nine vec4 worth of params packed as 36 floats:
 *   0..3   = p0      (master_alpha, density, opacity, extinction)
 *   4..7   = p1      (view_distance, start_distance, near_fade, steps)
 *   8..11  = p2      (base_height, height_thickness, falloff, ground_hug)
 *   12..15 = p3      (noise_amt, noise_scale, patchiness, anisotropy)
 *   16..19 = p4      (wind_dir_x, wind_dir_y, evolution_time, wind_speed)
 *   20..23 = color   (r, g, b, lightning_clamp)
 *   24..27 = scatter (sun_on, moon_on, lightning_on, flashlight_on)
 *   28..31 = camera  (0, 0, 0, debug_mode)   — refresh side fills xyz
 *                                              from `glr.fd.vieworg`
 *   32..35 = proj    (0, 0, horizon_haze, 0) — refresh side fills .xy
 *                                              from gl_znear + zfar
 *
 * Refresh-side hook `R_AvfxVolfog_RefreshActiveKeepalive(void)` is
 * called once per 3D frame BEFORE the FBO rebuild decision (same
 * hoisted-refresh ordering rule as the P1j-C god rays Fix 1); that
 * is where the AVFX side computes the active flag and informs refresh
 * via `R_AvfxVolfog_SetActiveKeepalive(bool)` so the scene FBO +
 * sampleable depth texture + blur ping-pong pool stay allocated
 * regardless of `gl_bloom` state. */
void CL_AVFX_GetVolfogParams(float out[36]);

/* P1j-D2 2026-05-25 — AVFX volumetric clouds uniform feeder.  Returns
 * eight vec4 worth of params packed as 32 floats; layout matches the
 * `avfx_volclouds_*` slots documented in `glRefdef_t`.  Refresh side
 * fills the additional `camera.xyz` vec4 from `glr.fd.vieworg`.
 *
 * Computes per-frame state on entry — there is NO separate refresh-side
 * keep-alive hook for volclouds, because P1j-D2 composes inside
 * `GLS_AVFX_SKY` rather than running as a new postprocess pass (Codex
 * Q-C1 binding).  All zero when clouds are disabled. */
void CL_AVFX_GetVolcloudsParams(float out[36]);
/* Exact source-shaping inputs for the standalone cloud pass.  The refresh
 * module consumes this single resolved value instead of reimplementing the
 * quality multiplier or reading a partially different cvar snapshot. */
typedef struct cl_avfx_volcloud_shader_shape_s {
    int layers;
    int rich_noise;
    int steps;
    int shadow_steps;
} cl_avfx_volcloud_shader_shape_t;
void CL_AVFX_GetVolcloudsShaderShape(cl_avfx_volcloud_shader_shape_t *out);
/* P1j-D2 F2 — fill 4 vec4s with the top-4 active lightning strike sky
 * anchors (verts[0][0] — bolt birth point, where it emerges from sky).
 * .xyz = world position; .w = bolt brightness envelope (0..1).  Zero
 * when no strikes active. */
void CL_AVFX_GetVolcloudsStrikes(vec4_t out_strikes[4]);
/* P1j-D3 F5 v1 2026-05-26 — temporal jitter uniform.
 * `.x` = strength (cvar `cl_avfx_volclouds_temporal_jitter`, 0..1).
 * `.y` = per-frame golden-ratio phase offset in [0,1).
 * `.z`/`.w` = reserved.  Zero when clouds are disabled. */
void CL_AVFX_GetVolcloudsTemporal(float out[4]);
/* TZ 2026-05-30 D4-A — blue-sky color model.  Two vec4 (8 floats):
 * (model_on, intensity, saturation, horizon_fade) + (cloud_preserve,
 * storm_morph_eff, reserved, reserved).  Zero when off / master off. */
void CL_AVFX_GetSkyBlue(float out[8]);
/* TZ 2026-05-30 D4-A — multi-layer volcloud params.  Control vec4 +
 * 3 vec4 per layer (4 + 12*VC_LAYERS = 40 floats).  Zero when the
 * layered model is off → shader uses the single-field path. */
void CL_AVFX_GetVolcloudsLayers(float out[40]);
/* D4-A.Perf-2 — adaptive raymarch perf controls: (coarse_mul, trans_cutoff,
 * reserved, reserved).  Pure cvar read. */
void CL_AVFX_GetVolcloudsPerf(float out[4]);

/* Q2PRO-X Phase 3e — fake puddle wet specular params.  Fills
 * `out[0..3]` = (highlight_intensity, sky_tint_mix, wobble_freq,
 * quality_tier).  Drives the GLS_AVFX_PUDDLE branch in the
 * fragment shader, which adds procedural moving highlights + sky
 * tint mix to puddle overlay quads so wet asphalt reads as wet
 * rather than just dark.  Returns all zero when puddle effect is
 * off so the shader branch collapses to a no-op (the bit itself
 * is gated on the draw side — non-puddle batches never set it). */
void CL_AVFX_GetPuddleParams(float out[4]);

/* Q2PRO-X Phase 3e v5 — debug uniform feeder.  Fills `out[0..3]`
 * with (debug_mode, 0, 0, 0) where debug_mode is 0..4 from the
 * `cl_avfx_rain_puddle_specular_debug` cvar.  Returns 0,0,0,0
 * for the normal case so the shader's debug branch is a no-op.
 * Read live each 3D frame so the cvar is responsive without
 * vid_restart. */
void CL_AVFX_GetPuddleDebug(float out[4]);

/* Q2PRO-X AVFX Phase A 2026-05-06 — GPU snow material uniforms.
 * Fills two vec4s read by the shader's GLS_AVFX_SNOW branch:
 *
 *   out0[0] = master strength (0=off, 1=full) — driven by
 *             `cl_avfx_snow_gpu` × `cl_avfx_snow_gpu_quality`
 *   out0[1] = world-noise amplitude `cl_avfx_snow_gpu_noise`
 *   out0[2] = relief illusion strength `cl_avfx_snow_gpu_relief`
 *   out0[3] = glitter / sparkle `cl_avfx_snow_gpu_glitter`
 *
 *   out1[0] = animation time (sec) — slow drift on the noise
 *   out1[1] = quality tier (0=low / 1=normal / 2=high)
 *   out1[2] = exposure-map enable (Phase C, 0 in Phase A)
 *   out1[3] = debug visualisation (0 = normal)
 *
 * Returns all zero when the master toggle is off so the shader
 * branch is a no-op (bound texture renders unchanged).  Read
 * each frame so cvar changes are live without vid_restart. */
void CL_AVFX_GetSnowGpuParams(float out0[4], float out1[4]);

/* Q2PRO-X 2026-05-13 — rain-on-eyes wet lens postprocess.
 * out[0] = wetness/blur amount, out[1] = time, out[2] = haze,
 * out[3] = reserved.  Returns zeroes when inactive.  The renderer
 * uses CL_AVFX_NeedRainLensPostprocess() to keep the postprocess
 * FBO path alive even when bloom/sharpen/color-grading are off. */
void CL_AVFX_GetRainLensParams(float out[4]);
bool CL_AVFX_NeedRainLensPostprocess(void);

/* Q2PRO-X 1.4 SP Geo Deform P2G-A S2a — AVFX-side reset notification
 * called by the refresh-owned SP geo deform module when geo-deform
 * parameters that affect visual offsets change.  Debounces on the
 * `generation` counter so the same generation reported twice in a
 * row (e.g. preset 0 forces master 0 → both callbacks fire) only
 * triggers one reset.  Resets receiver/spill/coverage/field state
 * that S2b will rebuild with deformed visual anchors. */
void CL_AVFX_GeoDeformChanged(const char *reason, uint32_t generation);

/* Q2PRO-X 2026-05-12 — AVFX weapon impacts on water/puddles.
 * Called from CL_ParseTEnt after the existing temp-entity
 * handling for each weapon-relevant TE.  `wsg` is the resolved
 * weapon-sound-group enum (WSG_*) — caller is expected to use
 * CL_ResolveHitscanImpact / CL_ResolveProjectileImpact (or the
 * TE-type fallback when those return WSG_NONE) so we know which
 * per-weapon cvar gate to consult.  `hit_dir` is optional (may
 * be NULL when the TE does not encode an impact direction).
 *
 * No-op when AVFX master is off, when cl_avfx_weapon_impacts is
 * off, when the per-weapon cvar is off, or when the impact point
 * is not on real water (CONTENTS_WATER) or a visible AVFX puddle
 * / flow surface. */
/* Terminal endpoints preserve rigid marks under BSP water, without another
 * surface splash. EntryPath requires an actual air -> water crossing;
 * BspWaterDirect is the explicit server TE_SPLASH surface event. */
void CL_AVFX_WeaponWaterImpact(int wsg, const vec3_t pos, const vec3_t hit_dir);
void CL_AVFX_WeaponWaterImpactPath(int wsg, const vec3_t start,
                                   const vec3_t end, const vec3_t hit_dir);
void CL_AVFX_WeaponWaterEntryPath(int wsg, const vec3_t start,
                                  const vec3_t end, const vec3_t hit_dir);
void CL_AVFX_WeaponWaterImpactFireTrace(int wsg, const vec3_t start,
                                        const vec3_t forward);
void CL_AVFX_WeaponWaterImpactBspWaterDirect(int wsg, const vec3_t pos,
                                             const vec3_t hit_dir);

/* Hidden regression seam for the water-bed contract.  It drives the real
 * heavy-weapon water-impact path and reports the actual persistent weapon
 * stain and transient BSP-water ripple pools; no policy is duplicated here. */
typedef struct {
    int    stain_count;
    vec3_t stain_pos;
    vec3_t stain_normal;
    int    ripple_count;
    vec3_t ripple_pos;
} q2px_weapon_water_bed_fixture_t;

void CL_AVFX_WeaponWaterBedForFixture(
    int wsg, const vec3_t start, const vec3_t end, const vec3_t hit_dir,
    q2px_weapon_water_bed_fixture_t *out);

/* Each leg drives the real emitter. The prior visual timestamp is backdated
 * between legs so the transient throttle cannot conceal a duplicate. */
typedef struct {
    int entry_rings;
    int terminal_rings, terminal_steam;
    int point_rings, point_steam;
    int submerged_entry_rings;
    int next_shot_rings;
    int terminal_stains;
    vec3_t stain_pos;
} q2px_weapon_water_once_fixture_t;
void CL_AVFX_WeaponWaterOnceForFixture(
    int wsg, const vec3_t start, const vec3_t end, const vec3_t hit_dir,
    q2px_weapon_water_once_fixture_t *out);

/* AVFX no-contact lethal trigger voids (Codex TZ 2026-06-26).
 * Shared classifier: reject AVFX receivers/contacts inside lethal
 * trigger_hurt (dmg >= cl_avfx_no_contact_hurt_dmg) brush volumes.
 * Built from the loaded BSP entity string (no map/texture hardcode). */
bool CL_AVFX_PointInNoContactVolume(const vec3_t p);
bool CL_AVFX_StaticSurfacePointInNoContactVolume(const vec3_t p);
bool CL_AVFX_BoxInNoContactVolume(const vec3_t bmins, const vec3_t bmaxs);
void CL_AVFX_NoContact_RebuildIfNeeded(void);

/* ------------------------------------------------------------------
 * TZ 2026-07-30 — Performance & Budget HUD telemetry.
 *
 * ONE typed read of the AVFX layer's already-maintained per-frame counters and
 * effective family states.  Every field here is a value AVFX computes anyway,
 * so a read costs nothing and adds no probe: `avfx_stats` is memset and refilled
 * every frame by the emit paths, the pool counters are plain ints, and the
 * family flags come from the same effective-gate helpers the emitters use.
 *
 * This is deliberately NOT `cl_avfx_info` and NOT `cl_avfx_perf_snapshot`: no
 * text is produced, nothing is reset, and no diagnostic is activated.
 *
 * `capacity == 0` means "this family has a count but no named capacity" — the
 * HUD then shows a count instead of inventing a denominator.
 * ------------------------------------------------------------------ */

typedef enum {
    Q2PX_AVFX_HUD_ENABLED,          /* master + global gate pass */
    Q2PX_AVFX_HUD_GLOBAL_DISABLED,  /* cl_avfx_global_disable */
    Q2PX_AVFX_HUD_MASTER_OFF,       /* current-mod cl_avfx is 0 */
    Q2PX_AVFX_HUD_POLICY_BLOCKED,   /* demo/multiplayer policy blocks AVFX */
} q2px_avfx_hud_gate_t;

/* One row's worth of family truth.  `requested` is the user's cvar, `effective`
 * adds every parent/capability gate — the HUD shows a requested-but-blocked
 * family with its reason instead of hiding what the user switched on. */
typedef struct {
    bool requested;
    bool effective;
    int  value;
    int  capacity;
} q2px_avfx_hud_family_t;

typedef struct {
    q2px_avfx_hud_gate_t gate;

    int  preset;
    int  quality;
    int  weather_level;
    bool competitive_active;

    /* weather / particles / contacts */
    q2px_avfx_hud_family_t rain;             /* realistic streaks this frame */
    q2px_avfx_hud_family_t rain_drops;       /* close drops this frame */
    q2px_avfx_hud_family_t rain_impacts;     /* accepted ground impacts */
    q2px_avfx_hud_family_t snow;             /* flakes submitted this frame */
    q2px_avfx_hud_family_t snow_field;       /* accumulated-snow field state */
    q2px_avfx_hud_family_t ash;              /* ash / mist particle family */
    q2px_avfx_hud_family_t lava_steam;       /* live steam puffs / cap */
    q2px_avfx_hud_family_t contacts;         /* snow-water + lava-steam contacts */
    q2px_avfx_hud_family_t player_contact;   /* PCE-1 live contact records / pool */
    q2px_avfx_hud_family_t lightning;        /* storm lightning */

    /* water / puddles / runoff */
    q2px_avfx_hud_family_t puddles;          /* live puddle decals / cap */
    q2px_avfx_hud_family_t puddle_rings;     /* live rings / cap */
    q2px_avfx_hud_family_t runoff;           /* live streams / cap */
    q2px_avfx_hud_family_t foam;             /* live foam bubbles / cap */
    q2px_avfx_hud_family_t ripples;          /* live ripple events / cap */
    q2px_avfx_hud_family_t splashes;         /* live splash events / cap */
    q2px_avfx_hud_family_t flow;             /* flow segments emitted this frame */
    q2px_avfx_hud_family_t water;            /* AVFX water master */

    /* reflections / mirrors */
    q2px_avfx_hud_family_t mirror;
    q2px_avfx_hud_family_t reflections;      /* either of the two below */
    q2px_avfx_hud_family_t puddle_reflections;
    q2px_avfx_hud_family_t water_reflections;

    /* fog / clouds */
    q2px_avfx_hud_family_t volfog;
    q2px_avfx_hud_family_t volclouds;

    /* sky / celestial */
    q2px_avfx_hud_family_t meteors;          /* live meteors / pool */
    q2px_avfx_hud_family_t meteor_trains;    /* live trains / pool */
    q2px_avfx_hud_family_t meteor_particles; /* live particles / pool */
    q2px_avfx_hud_family_t meteor_impacts;   /* live impacts / pool */
    q2px_avfx_hud_family_t comets;           /* live comets / pool */
    q2px_avfx_hud_family_t ships;            /* spaceships master */
    q2px_avfx_hud_family_t stars;            /* stars master */
    q2px_avfx_hud_family_t godrays;          /* sun god-rays master */

    /* black hole */
    q2px_avfx_hud_family_t blackhole;
    q2px_avfx_hud_family_t blackhole_consumption;

    /* surface materials / objects */
    q2px_avfx_hud_family_t surface_materials;
    q2px_avfx_hud_family_t surface_drawing;
    q2px_avfx_hud_family_t grass;            /* packed grass instances this frame */

    /* audio + workers */
    q2px_avfx_hud_family_t audio_loops;      /* ambient loops driven this frame */
    int  jobs_workers;                       /* live worker threads */
    int  jobs_workers_configured;            /* cl_avfx_cpu_workers */
    uint64_t jobs_last_wall_us;
    uint64_t jobs_last_max_us;
    uint64_t jobs_last_total_us;
    int  jobs_last_participants;

    /* atlas upload volume already tracked by the coverage/spill/footprint
     * builders — a real byte count, not an estimate. */
    uint64_t upload_bytes_last;
} q2px_avfx_hud_state_t;

void CL_AVFX_GetPerfHudState(q2px_avfx_hud_state_t *out);

/* HUD-owned AVFX CPU sampling.  The HUD latches its own burst flag at the SAME
 * single per-frame site as the manual `cl_avfx_perf` flag, so one clock-read
 * pair feeds two independent accumulators and the manual window, its counters,
 * its periodic print and `cl_avfx_perf_snapshot` never move because of the HUD.
 *
 * `TakePassUs` validates `burst_id` and zeroes what it hands out, so a burst is
 * consumed exactly once and a late/foreign sample can never be folded in. */
int  CL_AVFX_PerfHudPassCount(void);
const char *CL_AVFX_PerfHudPassName(int pass);
bool CL_AVFX_PerfHudTakePassUs(uint32_t burst_id, uint64_t *out_us,
                               uint32_t *out_calls, int max_passes);
void CL_AVFX_PerfHudResetPassUs(void);
extern unsigned cl_avfx_nc_rej_floor, cl_avfx_nc_rej_field, cl_avfx_nc_rej_sky,
                cl_avfx_nc_rej_lightning, cl_avfx_nc_rej_meteor, cl_avfx_nc_rej_overlay;
extern unsigned cl_avfx_sky_probe_lookups, cl_avfx_sky_probe_traces;
extern unsigned cl_avfx_sky_probe_cache_replacements;

#endif // USE_CLIENT
