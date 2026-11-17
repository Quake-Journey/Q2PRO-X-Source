/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

#include "gl.h"

/* Private geometric renderer owned by AVFX Surface Materials.  Callers outside
 * that deep module use R_AvfxSurfaceMaterials_* wrappers, never this interface. */
bool R_AvfxSurfaceSnakes_Prepare(const r_avfx_surface_materials_t *snap);
/* True only when the selected public species is the all-geometric Snake
 * profile.  This is source-profile intent, not readiness: callers must use
 * ProfileReady before allowing the analytic evaluator to yield ownership. */
bool R_AvfxSurfaceSnakes_OwnsCompleteCrawlerFamily(
    const r_avfx_surface_materials_t *snap);
bool R_AvfxSurfaceSnakes_ProfileReady(const r_avfx_surface_materials_t *snap);
bool R_AvfxSurfaceSnakes_Active(const r_avfx_surface_materials_t *snap,
                               bool material_ready);
void R_AvfxSurfaceSnakes_Draw(const r_avfx_surface_materials_t *snap,
                             GLuint material_albedo, GLuint material_normal,
                             int material_layer, bool material_ready);
/* One deep publication seam: callers never inspect or reproduce prey state. */
void R_AvfxSurfaceSnakes_PublishPredationUniforms(void);
void R_AvfxSurfaceSnakes_Contact(q2px_wildlife_contact_kind_t kind,
                                 const vec3_t start, const vec3_t end,
                                 float radius, float strength,
                                 uint32_t effects);
bool R_AvfxSurfaceSnakes_PopEvent(r_avfx_wildlife_event_t *out);
int R_AvfxSurfaceSnakes_CopySurfaceContacts(
    r_avfx_snake_surface_contact_t *out, int capacity);
/* Local-SP combat: one synchronous, camera-independent service call, one
 * idempotent outcome application, and one reset shared by master-off / map
 * change / renderer restart.  See inc/refresh/refresh.h for the contract. */
int  R_AvfxSurfaceSnakes_ServiceCombat(const r_avfx_surface_materials_t *snap,
                                       const r_avfx_snake_combat_request_t *req,
                                       r_avfx_snake_combat_candidate_t *out,
                                       int capacity);
void R_AvfxSurfaceSnakes_ApplyCombatOutcome(const q2px_snake_outcome_t *o);
void R_AvfxSurfaceSnakes_ResetCombat(void);
void R_AvfxSurfaceSnakes_CombatInfo(int *out_services, int *out_candidates,
                                    int *out_engaged, int *out_targets,
                                    int *out_strikes, int *out_deaths,
                                    unsigned *out_service_us);
void R_AvfxSurfaceSnakes_CombatPressure(int *out_eligible, unsigned *out_pin_dropped,
                                        int *out_budget);
void R_AvfxSurfaceSnakes_CombatStarvation(int *out_seen, int *out_starved,
                                          float *out_worst_wu);
void R_AvfxSurfaceSnakes_WorldUploaded(void);
void R_AvfxSurfaceSnakes_FreeWorld(void);
void R_AvfxSurfaceSnakes_Shutdown(void);
