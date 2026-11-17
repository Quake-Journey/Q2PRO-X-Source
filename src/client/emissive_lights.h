/*
Copyright (C) 2026 Q2PRO-X authors

Q2PRO-X 1.4 — `gl_emissive_lights` map-emissive local illumination.
Public API.  See `emissive_lights.c` and `doc/archive/specifications/tz_2026-05-26_emissive_map_lights_local_illumination.md`.

Phasing:
  E0 — source cache (visible non-warp BSP SURF_LIGHT faces + snapped
       spawn-pad/destination markers) built on map load and exposed via
       diagnostics.  Compiler light/light_* markers are never runtime emitters.
  E1 — per-frame V_AddLight emission for active sources within budget /
       range / flicker (THIS file: E0 + E1).
  E2 — AVFX material-local boost via dedicated static-emissive shader UBOs.
  E3 — self-glow + optional bloom (later landing).
*/

#ifndef Q2PROX_EMISSIVE_LIGHTS_H
#define Q2PROX_EMISSIVE_LIGHTS_H

#include "shared/shared.h"

/* One-shot init (cvars + command).  Called from `CL_AVFX_Init`. */
void CL_EmissiveLights_Init(void);

/* Rebuild source cache from `cl.bsp` on map load.  Called after
 * `CL_RegisterBspModels` succeeds. */
void CL_EmissiveLights_RebuildCache(void);

/* Per-frame: select active sources within budget and `V_AddLight` each.
 * Called from `CL_AddEntities` next to other dlight feeders.  Safe to call
 * with cl.bsp == NULL (no-op). */
void CL_EmissiveLights_AddFrameLights(void);

/* Predicate used by `shader_setup_3d` (renderer) to identify and exclude
 * static emissive dlights from the gameplay-only `gl_dynamic_local_*`
 * UBO scan.
 *
 * Returns true iff `dl_origin` is within 4 wu of an emissive source
 * emitted this frame. */
bool CL_EmissiveLights_IsEmissiveDlight(const vec3_t dl_origin);

/* Kind hint for diagnostics / renderer filtering.  Returns:
 *   -1   not an emissive dlight (or no match)
 *    0   EMISSIVE_KIND_SURFACE
 *    1   EMISSIVE_KIND_SPAWN (player starts snapped to compact nearby
 *         support geometry / destination markers; raw info_player_* origins
 *         excluded)
 *
 * Renderer uses this to filter emissive entries from the gameplay
 * `gl_dynamic_local_*` UBO (gameplay-only after Codex B-prime split). */
int  CL_EmissiveLights_GetDlightKind(const vec3_t dl_origin);

/* TZ #2 E1 v4 2026-05-27 (Codex Option B-prime) — fill two parallel
 * static-emissive AVFX material UBO families from the source cache.
 *
 * `map_origins/colors` and `meta` (32 slots): visible non-warp SURF_LIGHT
 * surfaces only.  Compiler light/light_* markers are excluded before both
 * normal V_AddLight emission and AVFX material UBO generation.
 * `spawn_origins/colors` and `meta` (32 slots): player starts snapped to
 * compact nearby support geometry + destination-style markers.  Raw player
 * `info_player_*` origins are excluded because Q2 renders them invisible,
 * producing light pools with no visible source.
 *
 * Selection inside each family is stable priority (`base_strength *
 * base_radius` + seed tiebreak) — NO camera proximity, NO PVS gate by
 * default — so static map lighting feels always-on.  The material path is
 * gated by `gl_dynamic`, inherits `gl_dynamic_radius` /
 * `gl_dynamic_softness` / `gl_dynamic_alpha`, and is not limited by the
 * legacy `V_AddLight` MAX_DLIGHTS budget.  Flicker, intensity_cvar,
 * range / range_scale all applied.
 *
 * Meta layout for both:
 *   .x = count  (float, map 0..128, spawn 0..32)
 *   .y = softness shape exponent (mirrors gl_dynamic_softness role)
 *   .z = alpha contribution scale
 *   .w = reserved (0)
 *
 * Off-state: count = 0 → shader emissive loop short-circuits. */
void CL_EmissiveLights_GetMaterialUBO(vec4_t map_origins[128],
                                      vec4_t map_colors[128],
                                      vec4_t map_meta,
                                      vec4_t spawn_origins[32],
                                      vec4_t spawn_colors[32],
                                      vec4_t spawn_meta);

#endif
