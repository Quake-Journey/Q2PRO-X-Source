/*
 * Q2PRO-X 1.5 AVFX Surface Volumes — refresh (GPU) half, internal API.
 *
 * Consumes the immutable generation published by the client at the
 * client->refresh seam (R_AvfxSurfaceVolumes_Publish, declared in refresh.h).
 * Owns the candidate lobes, the independent volume-noise texture, the static
 * lobe-record texture, the per-frame visible-index buffer, ONE production
 * program and the late translucent draw.
 *
 * Cold OFF constructs nothing: no noise, no buffers, no program, no draw and no
 * measurable CPU work beyond one branch.
 */
#ifndef REFRESH_AVFX_SURFACE_VOLUMES_H
#define REFRESH_AVFX_SURFACE_VOLUMES_H

#include "gl.h"

/* Renderer lifecycle. */
void R_AvfxSurfaceVolumes_Init(void);
void R_AvfxSurfaceVolumes_Shutdown(void);
/* Map teardown / world-buffer free: drop everything keyed to the current world
 * so a later enable rebuilds instead of drawing against a dead generation. */
void R_AvfxSurfaceVolumes_FreeWorldResources(void);

/* Whether a named loading preparation is needed for the CURRENT published
 * generation in the CURRENT renderer context.  Derived from concrete resources,
 * never from the diagnostic state. */
bool R_AvfxSurfaceVolumes_NeedsPreparation(void);
/* The single named preparation step (shader prewarm step 18).  It compiles the
 * exact production sources, builds the noise / candidates / buffers and, where
 * the backend needs driver materialisation, performs a scissored first draw
 * with the real production VAO / layout / state. */
void R_AvfxSurfaceVolumes_PrepareGeneration(void);

/* The late translucent pass.  No-op unless a complete generation is drawable. */
void R_AvfxSurfaceVolumes_Draw(void);
/* Physical-SURF_SKY split.  The early half consumes the already-authored sky
 * stencil before opaque aliases; the late ordinary call consumes the matching
 * world half only when this function really submitted a draw. */
bool R_AvfxSurfaceVolumes_SkyPassWanted(void);
bool R_AvfxSurfaceVolumes_DrawSkyPass(void);
int R_AvfxSurfaceVolumes_DebugBoxClusters(const float mins[3],
                                          const float maxs[3],
                                          int *out, int cap, bool *fail_open);
struct r_avfx_sv_region_s;
bool R_AvfxSurfaceVolumes_DebugCaptureBounds(const r_avfx_sv_region_t *r,
                                             const r_avfx_sv_source_t *src,
                                             float out_mins[3],
                                             float out_maxs[3]);
/* Reuse the exact prepared volume stream in secondary views.  Receiver mode
 * reflects lobe centres about `normal.x = dist` and assumes the caller has
 * installed an exact stencil receiver.  Capture mode draws the unmodified
 * volumes into the caller-owned planar mirror FBO/current reflected camera. */
void R_AvfxSurfaceVolumes_DrawReceiverReflection(const vec3_t normal,
                                                  float dist,
                                                  float strength);
/* `receiver_scissor` is the caller-owned capture-target pixel rectangle.  The
 * capture viewport is [0,width)x[0,height); NULL/invalid input keeps every
 * region.  Passing this owner-known state avoids a synchronous GL query. */
void R_AvfxSurfaceVolumes_DrawMirrorCapture(const GLint receiver_scissor[4],
                                             int width, int height);
bool R_AvfxSurfaceVolumes_DrawMirrorCaptureSkyPass(
    const GLint receiver_scissor[4], int width, int height);

/* THE drawable predicate: concrete current resources plus the immutable
 * snapshot.  The diagnostic state never gates a draw. */
bool R_AvfxSurfaceVolumes_DrawArmed(void);

#endif /* REFRESH_AVFX_SURFACE_VOLUMES_H */
