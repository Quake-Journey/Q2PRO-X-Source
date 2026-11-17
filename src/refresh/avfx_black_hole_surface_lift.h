/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 7 Surface Matter Lift, refresh-side pass API.
*/
#ifndef REFRESH_AVFX_BLACK_HOLE_SURFACE_LIFT_H
#define REFRESH_AVFX_BLACK_HOLE_SURFACE_LIFT_H

/* Accepted MIST-style SURF_SKY split: sky half immediately after the skybox,
 * world half with normal depth at the former single-pass insertion point. */
void R_DrawAvfxBlackHoleSurfaceLiftSkyPass(void);
void R_DrawAvfxBlackHoleSurfaceLiftWorldPass(void);
/* Replays the same immutable instances inside already-owned reflected cameras.
 * Mirror capture supplies a physical SURF_SKY stencil; wet capture supplies the
 * puddle/water receiver stencil and its ripple parameters. */
void R_DrawAvfxBlackHoleSurfaceLiftMirrorCapture(float receiver_strength);
void R_DrawAvfxBlackHoleSurfaceLiftWetCapture(float receiver_strength,
                                               float distort_amt,
                                               float distort_speed,
                                               bool water_mode);
bool R_AvfxBlackHoleSurfaceLift_WillMarkSky(void);
void R_AvfxBlackHoleSurfaceLift_GetDiagnostics(int *sky_instances,
                                                int *world_instances,
                                                int *texture_batches,
                                                int *upload_bytes);
void R_AvfxBlackHoleSurfaceLift_GetReflectionDiagnostics(int *mirror_instances,
                                                          int *puddle_instances,
                                                          int *water_instances);

/* Loading-screen prewarm: compile/link the program so there is no first-use
 * compile in gameplay.  Returns true when done (or safely skipped). */
bool R_AvfxBlackHoleSurfaceLift_Prewarm(void);

/* Free GL resources at renderer shutdown / vid_restart. */
void R_AvfxBlackHoleSurfaceLift_Shutdown(void);

#endif /* REFRESH_AVFX_BLACK_HOLE_SURFACE_LIFT_H */
