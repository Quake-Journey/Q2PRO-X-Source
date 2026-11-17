/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_drawing.h — AVFX Surface Materials: Drawing / Рисование.
 *
 * ONE deep client module owns the whole feature: the authoritative vector
 * document, its strict non-executable Q2DR container, per-mod/per-map storage,
 * undo/redo, the editor overlay, editor input ownership and the CPU raster
 * staging that produces derived pages.  The existing refresh-side Surface
 * Materials module owns GPU residency and the single BSP draw seam; there is no
 * second world pass, no per-stroke entity/decal and no texture per drawing.
 *
 * Callers see the small interface below and never learn document arrays or file
 * records.  Everything else — parsing, path resolution, atomic save, anchoring,
 * resampling, dirty-page calculation, editor layout — is private.
 *
 * Input ownership is a release blocker, so it is stated here rather than left to
 * an implementation detail:
 *
 *   Paint      the visible cursor owns the mouse; the camera is FROZEN for the
 *              whole mode, not only while a button is held; drawing is enabled.
 *   Navigate   mlook owns relative mouse input; the camera moves; drawing and
 *              the paint target are disabled until Paint is explicitly restored.
 *
 * The freeze is implemented where the engine actually decides it — the module
 * declares itself in IN_GetCurrentGrab() through CL_AvfxSurfaceDrawing_OwnsMouse(),
 * so the platform layer never drains raw deltas at all.  Every transition,
 * overlay change, focus loss, `vid_restart` and backend switch must call
 * CL_AvfxSurfaceDrawing_InputBarrier(), which re-applies the grab state (that is
 * what zeroes the platform accumulator) and releases every held key/button, so
 * nothing is replayed as a one-frame camera jerk or a stuck +attack.
 */

#ifndef AVFX_SURFACE_DRAWING_H
#define AVFX_SURFACE_DRAWING_H

#include "shared/shared.h"

/* --- Q2DR v1 container: strict, versioned, little-endian, NON-EXECUTABLE ----
 * A drawing document is DATA.  It is never executed through Cbuf_AddText, exec,
 * aliases or the cfg parser, and no loaded name or text ever reaches command
 * execution.  Every limit below is checked with 64-bit arithmetic BEFORE any
 * allocation, and any violation fails closed to the previous valid file. */
#define Q2DR_MAGIC          MakeRawLong('Q', '2', 'D', 'R')
/* v2 (2026-08-04) adds the required IDNT chunk: the canonical mod id and the
 * sanitized map name as STRINGS.  v1 stored only their lengths in the header,
 * so a file never actually stated which mod and map it belonged to.  v1 files
 * are still readable through one explicit, reported migration path — see
 * `drawing_parse_` — never by relaxing the v2 contract. */
/* v3 (2026-08-05) adds two required chunks and two stroke fields:
 *
 *   EFCT  the bounded effect-group table.  Group 0 is permanently STATIC and
 *         is never stored; a non-zero group carries blink/deformation flags,
 *         their parameters and a deterministic phase seed.
 *   REGN  the canonical vector regions a Contour Fill resolved to.  A region
 *         is authoritative geometry in face-local coordinates, NOT a copy of
 *         the quality-dependent atlas bitmap, so a reload at a different
 *         quality reproduces the same shape.
 *
 * v1 and v2 stay readable and migrate in memory to effect group 0 with no
 * regions; a file is never rewritten merely because it was inspected. */
#define Q2DR_VERSION        3
#define Q2DR_VERSION_V2     2
#define Q2DR_VERSION_LEGACY 1
#define Q2DR_MAX_BYTES      (128 * 1024 * 1024)
#define Q2DR_MAX_LAYERS     256
#define Q2DR_MAX_STROKES    131072
#define Q2DR_MAX_POINTS     4000000
#define Q2DR_MAX_NAME       96

/* Explicit, guarded document maxima for the v3 additions.  They are declared
 * here rather than buried as magic numbers so the parser, the editor and the
 * capacity preflight all quote the same limit. */
#define Q2DR_MAX_EFFECTS       1024   /* effect groups per document */
#define Q2DR_MAX_REGIONS       4096   /* resolved contour regions per document */
#define Q2DR_MAX_REGION_LOOPS  64     /* outer + holes, per region */
#define Q2DR_MAX_LOOP_POINTS   8192   /* vertices in one loop */
#define Q2DR_MAX_REGION_POINTS 1000000 /* total loop vertices per document */

/* Effect flag bits.  UNKNOWN BITS REJECT: an old build must refuse a document
 * that asks for an effect it cannot present rather than silently drop it. */
#define Q2DR_EFFECT_BLINK      0x00000001u
#define Q2DR_EFFECT_DEFORM     0x00000002u
#define Q2DR_EFFECT_KNOWN_MASK (Q2DR_EFFECT_BLINK | Q2DR_EFFECT_DEFORM)

/* Parameter ranges (TZ 4).  The parser range-checks against exactly these. */
#define Q2DR_BLINK_HZ_MIN      0.05f
#define Q2DR_BLINK_HZ_MAX      8.00f
#define Q2DR_BLINK_HZ_DEFAULT  1.00f
#define Q2DR_BLINK_DEPTH_DEF   1.00f
#define Q2DR_DEFORM_HZ_MIN     0.05f
#define Q2DR_DEFORM_HZ_MAX     4.00f
#define Q2DR_DEFORM_HZ_DEFAULT 0.70f
#define Q2DR_DEFORM_WU_MAX     8.00f
#define Q2DR_DEFORM_WU_DEFAULT 1.50f

/* Contour Fill gap tolerance (TZ 7.3) and the canonical analysis cell. */
#define Q2DR_GAP_TOL_MAX       12.0f
#define Q2DR_GAP_TOL_DEFAULT   3.0f
#define Q2DR_CONTOUR_CELL_WU   0.5f

/* REGN COORDINATE SEMANTICS (Q2DR v3, frozen by Codex ruling 2026-08-06):
 * a region's loop points are coordinates on the DETERMINISTIC DEVELOPMENT
 * (isometric unrolling) of the surface, seeded at the region's `bsp_face` -
 * NOT on any single plane.  The development is a pure function of the map's
 * topology and that seed face (BFS across shared edges within the seam cone,
 * plus the coplanar island bridge), so every consumer reconstructs the
 * identical chart across rebuilds and sessions.  For a flat surface the
 * development equals the seed face's canonical plane, which is why pre-ruling
 * documents on flat walls are byte-for-byte unaffected. */

/* Lifecycle. */
void CL_AvfxSurfaceDrawing_Init(void);
void CL_AvfxSurfaceDrawing_Shutdown(void);

/* Once per client frame, before rendering.  Zero work when the family master is
 * off and the editor is closed: it returns before any document, filesystem,
 * topology or raster work. */
void CL_AvfxSurfaceDrawing_Frame(void);

/* The current document revision.  Published ONCE per frame into the resolved
 * Surface Materials snapshot; every direct view and every reflected receiver
 * reads that published value, so a reflection can never observe a half-applied
 * edit or advance anything. */
uint32_t CL_AvfxSurfaceDrawing_Revision(void);

/* Derived pages actually resident this frame.  The Performance HUD shows this
 * OBSERVED number rather than a cvar, so a row can never claim work for a
 * path that did not run; 0 is the honest reading of the off state. */
int CL_AvfxSurfaceDrawing_ResidentPages(void);

/* The editor overlay is open (any mode). */
bool CL_AvfxSurfaceDrawing_OverlayActive(void);

/* Paint mode: the visible cursor owns the mouse and the camera is frozen.
 * Consumed by IN_GetCurrentGrab(); false in Navigate and when closed. */
bool CL_AvfxSurfaceDrawing_OwnsMouse(void);

/* Editor input.  Returns true when the event was consumed and must NOT reach a
 * gameplay bind. */
bool CL_AvfxSurfaceDrawing_KeyEvent(unsigned key, bool down);
void CL_AvfxSurfaceDrawing_CharEvent(int ch);
/* UTF-8 text entry for the layer-name field (Russian and English alike). */
bool CL_AvfxSurfaceDrawing_WantsText(void);
void CL_AvfxSurfaceDrawing_TextEvent(const char *utf8);

/* Raw window-pixel cursor position, from the one WM_MOUSEMOVE dispatcher every
 * overlay already uses.  In Paint the OS cursor is visible and ungrabbed, so
 * this — not a relative delta — is the authoritative pointer position. */
void CL_AvfxSurfaceDrawing_MouseEvent(int x, int y);

/* 2D overlay draw, from the same top-level seam the other modern overlays use. */
void CL_AvfxSurfaceDrawing_Draw(void);

/* Flush queued mouse deltas and release captured keys/buttons.  Called by the
 * module's own transitions AND by the engine on console/menu/chat priority
 * change, focus loss/Alt-Tab, `vid_restart` and a WGL/EGL switch. */
void CL_AvfxSurfaceDrawing_InputBarrier(const char *reason);

/* Map load / disconnect / demo seek: save a dirty document first, then drop
 * every map-keyed anchor and derived page. */
void CL_AvfxSurfaceDrawing_MapChanged(void);

/* The game directory is about to change: flush the dirty document to the OLD
 * mod's path before the root moves.  A dirty old-mod document is never routed
 * into the new mod. */
void CL_AvfxSurfaceDrawing_BeforeGamedirChange(void);

/* --- Drawing preset dataset bridge (consumed ONLY by the AVFX preset owner)
 *
 * The cfg carries the complete-map sidecar references as NON-EXECUTABLE
 * `// q2dr …` metadata plus one `// q2dr-set 1 <count> <sha>` family
 * manifest.  The owner integers follow the Surface Volumes owner enum order
 * (NONE, SHIPPED, USER_MOD, USER_GLOBAL, USER_MUSIC_MOD, USER_MUSIC_GLOBAL,
 * LOCAL); the two families are staged/validated together and either BOTH
 * commit or NEITHER does (ADR 2026-08-13). */
void CL_AvfxSurfaceDrawing_BeginPresetLoad(int owner, int slot,
                                           const char *shipped_id);
void CL_AvfxSurfaceDrawing_NotePresetReference(const char *line);
void CL_AvfxSurfaceDrawing_NoteDatasetManifest(const char *line);
bool CL_AvfxSurfaceDrawing_ValidatePresetLoad(void);
void CL_AvfxSurfaceDrawing_AbortPresetLoad(void);
bool CL_AvfxSurfaceDrawing_EndPresetLoad(void);
bool CL_AvfxSurfaceDrawing_CommitDatasetForPresetSave(int owner, int slot,
                                                      char **out_block,
                                                      const char **why);

#endif /* AVFX_SURFACE_DRAWING_H */
