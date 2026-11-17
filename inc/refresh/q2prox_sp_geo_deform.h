/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.4 SP Geo Deform — narrow public API.
 *
 * Codex S2 phasing answers (Q1 / Q2 binding):
 *   - one small header, one narrow contract;
 *   - no extern declarations scattered at AVFX call sites;
 *   - no raw evaluator internals exposed.
 *
 * Implementation lives in src/refresh/q2prox_sp_geo_deform.c.  Safe
 * to include from refresh, client, and any TU that participates in
 * AVFX visual emission.
 */

#pragma once

#include "common/bsp.h"
#include "shared/shared.h"

/* Flags reserved enum for Q2PX_SpGeoDeform_AdjustVisualPoint.
 * S2a ships only DEFAULT.  FORCE / BOUND_NEAR_LIQUID slots are
 * RESERVED for future sessions; current implementation ignores
 * non-DEFAULT bits.  Do not start using reserved bits without an
 * explicit Codex decision. */
#define Q2PX_GEO_VISUAL_DEFAULT             0
#define Q2PX_GEO_VISUAL_FORCE               (1 << 0)   /* reserved */
#define Q2PX_GEO_VISUAL_BOUND_NEAR_LIQUID   (1 << 1)   /* reserved */

/*
 * Adjusts an AVFX visual anchor point if SP geo deformation is active
 * and `cl_sp_geo_deform_avfx_sync` is enabled.  Otherwise copies the
 * input to the output unchanged.
 *
 * Inputs:
 *   in     — original BSP-space world position (e.g. a trace endpoint,
 *            puddle origin, snow cell anchor, ring centre).
 *   flags  — Q2PX_GEO_VISUAL_* bitmask.  S2a accepts DEFAULT (0) only.
 *
 * Outputs:
 *   out    — adjusted visual world position.  Always written, even
 *            when no adjustment is applied (equal to `in` in that
 *            case).  Caller may pass `out == in`.
 *
 * Returns true if a non-identity adjustment was written, false if the
 * output equals the input (gate closed, sync disabled, evaluator not
 * ready, etc.).
 *
 * Architecture contract (Codex S2 review):
 *   - CALLERS must use this ONLY for final visual emission points.
 *   - DO NOT feed the adjusted point back into CM_BoxTrace,
 *     CM_PointContents, surface-field bucketing, support probes,
 *     route traces, or anything else that depends on original BSP /
 *     cmodel coordinates.  Those paths stay in original space.
 *   - The split is "physical/support anchor = original; visual
 *     anchor = adjusted".  This helper produces the visual anchor.
 */
bool Q2PX_SpGeoDeform_AdjustVisualPoint(const vec3_t in, vec3_t out,
                                         int flags);

/*
 * Returns the current deformation generation counter.  Bumped each
 * time a geo-deform parameter that affects visual offsets changes
 * (master toggle, preset selection, seed, AVFX sync toggle, etc.).
 *
 * AVFX runtime caches that derived visual positions from a prior
 * generation should invalidate when this counter changes.  Pair with
 * `CL_AVFX_GeoDeformChanged()` (defined in src/client/avfx.c) which
 * does the actual reset and debouncing.
 */
uint32_t Q2PX_SpGeoDeform_Generation(void);

/*
 * True when SP geo deformation is the active render path for the current map
 * (gate open for local single player AND non-zero deformation params).  The
 * WGL tessellation module uses this as its parent gate: tessellation only
 * densifies an already-active deformation field.
 */
bool Q2PX_SpGeoDeform_Active(void);

void Q2PX_SpGeoDeform_Register(void);
void Q2PX_SpGeoDeform_Unregister(void);

/*
 * Returns true when the current cvar state may require an enlarged
 * render-only world surface buffer for geo-deform face subdivision.
 * This is intentionally a coarse allocation hint; the actual SP gate
 * is still evaluated in Q2PX_SpGeoDeform_BeginBuild().
 */
bool Q2PX_SpGeoDeform_MaySubdivideWorld(void);

/* Render-surface rebuild hooks used by src/refresh/surf.c. */
extern bool q2px_geo_deform_build_active;

void Q2PX_SpGeoDeform_DeformVertex(const mface_t *surf, vec_t *vbo);
void Q2PX_SpGeoDeform_NoteFaceBake(const mface_t *surf);
void Q2PX_SpGeoDeform_BeginBuild(const char *mapname);
void Q2PX_SpGeoDeform_EndBuild(void);

bool Q2PX_SpGeoRound_BuildActive(void);
float Q2PX_SpGeoRound_Amount01(void);
float Q2PX_SpGeoRound_Radius(void);
int Q2PX_SpGeoRound_Segments(void);
float Q2PX_SpGeoRound_AngleThresholdCos(void);
void Q2PX_SpGeoRound_NotePrepare(int candidate_faces,
                                  int vertical_entries,
                                  int line_groups,
                                  int raw_pairs,
                                  int overlap_pairs,
                                  int valid_edges,
                                  int prepared_edges);
void Q2PX_SpGeoRound_NotePrevalidate(int safe_edges);
void Q2PX_SpGeoRound_NoteClip(int attempts,
                               int clipped,
                               int clip_fail,
                               int basic_fail,
                               int lm_fail);
void Q2PX_SpGeoRound_NoteBuild(int edges, int verts);
