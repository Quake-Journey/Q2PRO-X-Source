/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_objects.h — Q2PRO-X 1.5 AVFX Surface Objects (grass) client
 * module.  Owns grass eligibility/cells over the neutral Surface Inventory,
 * deterministic world-anchored placement, bounded actor-interaction state,
 * the reusable one-frame packed instance buffer, and diagnostics.  The
 * refresh-side GL renderer lives in src/refresh/avfx_grass.c and only
 * consumes the packed buffer via refdef_t.
 *
 * This feature is independent of cl_avfx_preset.  It gates on the shared
 * master + demo/multiplayer policy (CL_AVFX_DemoMpPolicyAllows), NOT on the
 * weather-only avfx_should_emit().  Default OFF.
 */

#pragma once

#include "shared/shared.h"
#include "refresh/refresh.h"
#include "avfx_surface_materials.h"

/* Lifecycle (called from avfx.c). */
void CL_AVFX_SurfaceObjects_RegisterCvars(void);
void CL_AVFX_SurfaceObjects_RegisterCommands(void);
void CL_AVFX_SurfaceObjects_Reset(const char *reason);   /* map/disconnect/avfx_reset */
void CL_AVFX_SurfaceObjects_AddFrame(
    const q2px_wildlife_surface_fx_t *wildlife_fx,
    const r_avfx_snake_surface_contact_t *snake_contacts,
    int snake_contact_count);                            /* per-frame from CL_AVFX_AddFrameVisuals */
void CL_AVFX_SurfaceObjects_PrintInfo(void);             /* appended to cl_avfx_info */
void CL_AVFX_SurfaceObjects_Shutdown(void);

/* Effective gates.
 *   Configured = master + surface masters + demo/mp policy (prewarm superset).
 *   Active     = Configured && ca_active && cl.bsp (build/pack/upload/draw). */
bool CL_AVFX_SurfaceObjects_Configured(void);
bool CL_AVFX_SurfaceObjects_Active(void);
