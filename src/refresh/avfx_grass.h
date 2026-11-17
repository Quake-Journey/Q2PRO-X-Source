/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#pragma once

/*
 * Q2PRO-X 1.5 Surface Objects / GRASS 2026-07-11 — refresh-side (OpenGL)
 * instanced blade-cluster renderer.
 *
 * The client (src/client/avfx_surface_objects.c) fills glr.fd.avfx_grass /
 * num_avfx_grass each frame with a culled, LOD-thinned, interaction-resolved,
 * static-light-cached array of r_avfx_grass_t records (see inc/refresh/refresh.h).
 * The record field order IS the GL per-instance attribute layout: five 16-byte
 * vec4 lanes at byte offsets 0/16/32/48/64 (80 bytes total).  This module reads
 * that array once per frame, uploads it straight into a dynamic instance VBO and
 * draws every blade cluster with ONE glDrawElementsInstanced call.
 *
 * Faithful peer of the AVFX stars pass (raw named program + dedicated VAO +
 * manual state restore) and the AVFX snow-instanced path (per-frame orphan +
 * subdata instance VBO, per-instance vertex attribute divisors).  Opaque,
 * depth-tested, non-emissive scene geometry drawn after the BSP / material pass.
 */

/* Peer of GL_InitAvfxSnowInstancing — called from the R_Init tail. */
void R_AvfxGrass_Init(void);

/* Called from the R_Shutdown(total) teardown.  Releases every GL id and resets
 * the sticky compile-fail / from-binary latches (mirrors DropCache /
 * R_AvfxReleaseFileStaticGLObjects_). */
void R_AvfxGrass_Shutdown(void);

/* Called from GL_DrawSceneContent after the material pass, before the reflect
 * capture.  Reads glr.fd.avfx_grass / num_avfx_grass; no-op when empty. */
void R_AvfxGrass_Draw(void);

/* Build (or warm-load) the named grass program + geometry.  Used by the prewarm
 * dispatcher (case 13) and the first real draw.  Returns true when the program
 * is ready. */
bool R_AvfxGrass_BindIfNeeded(void);

/* True for a real world frame that contains grass and requests 2x..8x geometry
 * AA.  The scene-FBO owner uses this before allocation/bind decisions. */
bool R_AvfxGrass_SSAAWanted(void);
