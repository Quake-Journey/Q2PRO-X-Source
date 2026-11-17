/*
 * Q2PRO-X 1.5 — AVFX Preset Generator (engine adapter).
 *
 * One narrow public surface (TZ 2026-08-21 §4): initialization, one generate
 * entry driven by the UI preference cvars or an explicit seed, and read-only
 * access to the last successful result.  All policy tables, catalog data and
 * randomness live in the pure core (avfx_preset_generator_core.{h,c}).
 *
 * The adapter owns the ONE synchronous apply transaction (§5): validate the
 * complete plan first, arm the trusted mass-change window once, reset every
 * generator-owned cvar to its registration default through the SHARED writer
 * collector, apply the validated assignments, run one AVFX runtime reset,
 * and stop inherited preset music once.  A refused plan changes nothing.
 */

#ifndef CLIENT_AVFX_PRESET_GENERATOR_H
#define CLIENT_AVFX_PRESET_GENERATOR_H

#include "shared/shared.h"

/* Registers the UI preference cvars (cl_avfxgen_* — a namespace the
 * AVFX preset writer does NOT capture) and the console commands.  Called
 * from CL_AVFX_Init. */
void CL_AVFXPresetGenerator_Init(void);

/* Last successful generation, for diagnostics: returns false when none
 * happened this session. */
bool CL_AVFXPresetGenerator_LastResult(uint64_t *seed, uint64_t *plan_hash);

#endif /* CLIENT_AVFX_PRESET_GENERATOR_H */
