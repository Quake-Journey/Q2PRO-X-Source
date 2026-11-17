/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_mirror_surfaces.h — Q2PRO-X 1.5 AVFX Mirror Surfaces (refresh half).
 * Consumes the client-side receiver candidate descriptors + shared inventory
 * face ids and the accepted q2prox_bsp_tess patch domain.  Owns visible group
 * scoring/hysteresis/budget, the reflected camera / clip plane / reusable
 * planar-capture FBO, the arbitrary-normal SSR + patch/flat receiver material,
 * the reflected-scene subpass, GL-state ownership and the named shader
 * prewarm/cache.  Never allocates patch resources on EGL.
 */

#pragma once
#include "avfx_liquid_planar_policy.h"

#include "shared/shared.h"

void R_AvfxMirrorSurfaces_Init(void);
void R_AvfxMirrorSurfaces_FreeMapResources(void);
void R_AvfxMirrorSurfaces_Shutdown(void);

/* Single ordered draw hook from GL_DrawSceneContent — after world+bmodels+AVFX
 * material+grass+SSR capture, before the ordinary opaque alias models.  Reads
 * glr.fd internally.  No-op unless the client mirror mode is active, the world
 * SSR snapshot is valid and the backend is capable. */
void R_AvfxMirrorSurfaces_Draw(void);

/* Narrow extension seam invoked immediately after the accepted alias replay
 * inside a planar capture. `opaque` is the mirror effective-category snapshot. */
void R_AvfxMirrorSurfaces_DrawDynamicCapture(const void *opaque);
void R_AvfxDynamicReflectionFrameBegin(void);

/* Named-program prewarm hook (Auto prewarm dispatcher case).  Builds/loads the
 * mirror programs from the binary cache before the first gameplay draw. */
bool R_AvfxMirrorSurfaces_Prewarm(void);

/* EGL production-variant warmup seam.  While active, ordinary world BSP draws
 * target the exact reflected-scene colour+bloom layout used by the first real
 * planar mirror capture.  The caller owns the tiny viewport/scissor and the
 * representative BSP batches; this module owns its private FBO, sampler
 * feedback avoidance and symmetric restoration.  Never changes a visible
 * frame and is a no-op on native WGL. */
bool R_AvfxMirrorSurfaces_BeginWorldWarmTarget(void);
void R_AvfxMirrorSurfaces_EndWorldWarmTarget(void);

/* cl_avfx_info refresh-side counters (capture/plane/draw stats). */
void R_AvfxMirrorSurfaces_PrintInfo(void);
/* Shared liquid planar capture (Codex 2026-08-29): reflected static world for
 * one canonical liquid receiver plane into the reusable mirror target. */
bool R_AvfxMirrorSurfaces_CaptureLiquidPlane(const vec3_t normal, float dist,
                                             const int *receiver_faces, int num_receiver_faces,
                                             bool surface_objects, const avfx_lp_sample_bounds_t *sample_bounds);

/* Scoped reflected-world sample rejection plus the independent sky marker. */
void R_AvfxMirrorSurfaces_WorldStencil(bool write_sky, bool sky);
