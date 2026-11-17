/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 1 (Moon dust) refresh Module.

Draws the Moon-dust bridge: bounded ribbons of low-emission pale-gray dust peeling
from the Moon limb and curving into the accepted Package 1 black hole.  Consumes
the immutable client descriptor (CL_AVFX_GetBlackHoleConsumption) and the shared
Package 1 core/patch authority (R_AvfxBlackHole_GetPatch); it never rereads a raw
Moon or Black-Hole cvar and never rebuilds the Package 1 field.

The immutable stream is built once per frame.  Main sky and mirror captures draw
that same VBO; puddles/BSP water sample one shared direction-space texture.
*/
#ifndef AVFX_BLACK_HOLE_CONSUMPTION_REFRESH_H
#define AVFX_BLACK_HOLE_CONSUMPTION_REFRESH_H

/* Draw the Moon-dust bridge for the main view.  No-op (zero GL work) when the
 * client descriptor is not present.  Drawn at celestial-dome depth, after the sky
 * composite, masked so it emerges behind the Moon limb and fades into the core. */
void R_DrawAvfxBlackHoleConsumptionPass(void);

/* Build one camera-independent direction map for puddle/BSP-water reflected-ray
 * consumers.  No-op when both additional receiver switches are off. */
void R_AvfxBlackHoleConsumption_PrepareReflectionMap(void);

/* Body-indexed wet-reflection atlas slots.  One bounded representation feeds all
 * puddle/BSP-water receivers through ONE sampler/TMU; a wet receiver gates each
 * body by its own source BSP line-of-sight (Moon=vis.y, Earth=vis.x, Sun=vis.z).
 * No per-body Get/Bind/TMU (dispatch §8). */
#define AVFX_BHC_BODY_MOON   0
#define AVFX_BHC_BODY_EARTH  1
#define AVFX_BHC_BODY_SUN    2
#define AVFX_BHC_BODY_COUNT  3

typedef struct {
    unsigned texture;       /* the shared packed atlas (same handle for every body) */
    float center[3], axis_u[3], axis_v[3];
    float half_angle;
    int reflection_mask;
    int tile;               /* this body's atlas tile row */
    int active_tiles;       /* total tiles currently packed in the atlas */
    float tile_inset;       /* half-texel tile-space inset (0 when a single tile) */
} avfx_bhc_reflection_map_t;

/* Per-body basis + this body's tile in the shared atlas.  Returns false (and a
 * zeroed out) when the body has no valid layer this frame. */
bool R_AvfxBlackHoleConsumption_GetBodyReflectionMap(int body, avfx_bhc_reflection_map_t *out);
/* Bind the single packed atlas to TMU_AVFX_BH_CONSUMPTION for the wet composite. */
void R_AvfxBlackHoleConsumption_BindReflectionAtlas(void);

/* Draw the already-built stream into the currently bound mirror capture using
 * its reflected view/projection and physical SKY stencil.  Never re-simulates. */
void R_DrawAvfxBlackHoleConsumptionMirrorCapture(float receiver_strength);

/* True when the Moon-dust pass will emit draws this frame.  The sky pass ORs this
 * into glr.avfx_sky_stencil_alive so it stamps AVFX_STENCIL_BIT_SKY even when
 * stars / meteors / comets are all off.  Without it the dust's GL_EQUAL
 * sky-stencil test rejects every fragment and nothing is visible — the exact
 * failure the meteor/comet passes hit when they were gated only on stars
 * (see the tess.c sky-stencil note). */
bool R_AvfxBlackHoleConsumption_WillMarkSky(void);

/* True when Sun plasma is present this frame; the renderer ORs it into the bloom
 * keepalive so the bloom MRT + composite survive gl_bloom 0 for the Sun bloom pass. */
bool R_AvfxBlackHoleConsumption_SunBloomWanted(void);

/* Reflected-bloom diagnostics are recorded by the actual receiver consumers,
 * not inferred from the Sun keepalive.  They are reset at the next main pass. */
void R_AvfxBlackHoleConsumption_RecordMirrorBloom(int draws);
void R_AvfxBlackHoleConsumption_RecordWetBloom(int draws);

/* Real-draw prewarm of the dust program on the live backend, so no output-layout
 * signature lazy-compiles on the first gameplay frame (Hard Rule #20).  Gated on
 * the shared gl_shader_variant_warmup.  Returns true on success. */
bool R_AvfxBlackHoleConsumption_Prewarm(void);

void R_AvfxBlackHoleConsumption_DebugInfo(char *out, size_t out_size);

/* Idempotent teardown: delete GL resources while the context is valid, drop
 * handles after context loss.  Called from renderer shutdown. */
void R_AvfxBlackHoleConsumption_Shutdown(void);

#endif /* AVFX_BLACK_HOLE_CONSUMPTION_REFRESH_H */
