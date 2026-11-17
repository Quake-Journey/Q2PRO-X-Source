/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_volumes.h — AVFX Surface Volumes / Объёмный пар и дым.
 *
 * ONE deep client module owns the whole authoring half of the feature: the
 * authoritative region document, its strict non-executable `.q2sv` container,
 * the preset-bound storage identity, undo/redo, the editor overlay, editor
 * input ownership, the narrow picking adapter over the shared BSP topology
 * owner, and the immutable per-frame publication to the renderer.
 *
 * Callers see the small interface below and never learn document arrays, file
 * records or GPU details.  The renderer half (src/refresh/avfx_surface_volumes.c)
 * owns candidate lobes, the volume noise, the buffers, one production program,
 * the late translucent draw and the async GPU timer.
 *
 * Input ownership follows the accepted Surface Drawing contract verbatim:
 *
 *   Paint      the visible cursor owns the mouse; the camera is FROZEN for the
 *              whole mode, not only while a button is held; painting is enabled.
 *   Navigate   mlook owns relative mouse input; the camera moves; painting and
 *              the paint target are disabled until Paint is explicitly restored.
 *
 * Every transition, focus loss, `vid_restart` and backend switch goes through
 * CL_AvfxSurfaceVolumes_InputBarrier(), which re-applies the grab state and
 * releases every held key/button.
 */

#ifndef AVFX_SURFACE_VOLUMES_H
#define AVFX_SURFACE_VOLUMES_H

#include "shared/shared.h"

/* --- `.q2sv` v1 container: strict, versioned, little-endian, NON-EXECUTABLE --
 * A Volume document is DATA.  It is never executed through Cbuf_AddText, exec,
 * aliases or the cfg parser, and no loaded name or text ever reaches command
 * execution.  Every limit is checked with 64-bit arithmetic BEFORE any
 * allocation and any violation fails closed, leaving this family inert while
 * the map and every other AVFX subsystem keep working. */
#define Q2SV_MAGIC              MakeRawLong('Q', '2', 'S', 'V')
#define Q2SV_VERSION            1

/* Caps are TZ §11.5 and are quoted by the parser, the editor and the writer. */
#define Q2SV_MAX_BYTES          (16 * 1024 * 1024)
#define Q2SV_MAX_REGIONS        2048
#define Q2SV_MAX_REGION_POINTS  4096
#define Q2SV_MAX_FILE_POINTS    262144
#define Q2SV_MAX_NAME           64      /* bytes incl. terminator: 1..63 payload */

/* Emission direction, stored; never inferred from the marked orientation. */
typedef enum {
    Q2SV_DIR_UP = 0,
    Q2SV_DIR_NORMAL,
    Q2SV_DIR_MIXED,
    Q2SV_DIR_COUNT
} q2sv_dir_t;

/* The per-region schema, frozen by TZ §11.4.  Defaults and ranges live in ONE
 * table (`q2sv_field_table` in the .c) so the editor, the parser, the clamp,
 * the menu and the guard cannot drift apart. */
typedef enum {
    Q2SV_F_COLOR_R = 0, Q2SV_F_COLOR_G, Q2SV_F_COLOR_B,
    Q2SV_F_INTENSITY, Q2SV_F_DENSITY, Q2SV_F_OPACITY,
    Q2SV_F_SIZE, Q2SV_F_SIZE_VARIATION, Q2SV_F_SOURCE_WIDTH,
    Q2SV_F_EDGE_SOFTNESS, Q2SV_F_PLUME_HEIGHT, Q2SV_F_LIFETIME,
    Q2SV_F_RISE_SPEED, Q2SV_F_NORMAL_PUSH, Q2SV_F_BUOYANCY_BLEND,
    Q2SV_F_DRIFT_SPEED, Q2SV_F_DRIFT_ANGLE,
    Q2SV_F_TURB_AMOUNT, Q2SV_F_TURB_SCALE, Q2SV_F_TURB_SPEED,
    Q2SV_F_SPREAD, Q2SV_F_DISSIPATION, Q2SV_F_LIGHTING_RESPONSE,
    Q2SV_FIELD_COUNT
} q2sv_field_t;

/* Which user preset a document belongs to.  Shipped presets are read-only and
 * fork to a user slot on the first save. */
typedef enum {
    Q2SV_OWNER_NONE = 0,     /* unsaved draft for the current map */
    Q2SV_OWNER_SHIPPED,      /* shipped preset id, read-only */
    Q2SV_OWNER_USER_MOD,     /* per-mod user slot */
    Q2SV_OWNER_USER_GLOBAL,  /* global user slot */
    Q2SV_OWNER_USER_MUSIC_MOD,    /* per-mod musical user slot */
    Q2SV_OWNER_USER_MUSIC_GLOBAL, /* global musical user slot */
    Q2SV_OWNER_LOCAL,             /* the per-mod/per-map WORKING copy: what the
                                   * player tweaked on this map, autosaved and
                                   * restored on the next visit — the same
                                   * persistence principle as every other AVFX
                                   * parameter (PO, 2026-08-13) */
} q2sv_owner_t;

/* Lifecycle. */
void CL_AvfxSurfaceVolumes_Init(void);
void CL_AvfxSurfaceVolumes_Shutdown(void);

/* Once per client frame, before rendering.  Zero work when the master is off
 * and the editor is closed: it returns before any document, filesystem,
 * topology or publication work beyond the master branch. */
void CL_AvfxSurfaceVolumes_Frame(void);

/* The single client->refresh publication.  Called once per client frame from
 * the AVFX frame owner and once from CL_PrepRefresh before R_BeginRegistration,
 * exactly like Surface Materials, so the named preparation step sees the
 * requested state inside the loading window. */
void CL_AvfxSurfaceVolumes_PublishFrame(void);

/* Effective configured state (master on and cl_avfx on).  Consumed by the menu
 * refusal texts and by the prewarm gate; it never gates the draw. */
bool CL_AvfxSurfaceVolumes_Configured(void);

/* The editor overlay is open (any mode). */
bool CL_AvfxSurfaceVolumes_OverlayActive(void);
/* Paint mode: the visible cursor owns the mouse and the camera is frozen. */
bool CL_AvfxSurfaceVolumes_OwnsMouse(void);

/* Editor input.  Returns true when the event was consumed and must NOT reach a
 * gameplay bind. */
bool CL_AvfxSurfaceVolumes_KeyEvent(unsigned key, bool down);
bool CL_AvfxSurfaceVolumes_WantsText(void);
void CL_AvfxSurfaceVolumes_TextEvent(const char *utf8);
void CL_AvfxSurfaceVolumes_MouseEvent(int x, int y);
void CL_AvfxSurfaceVolumes_Draw(void);

/* Flush queued mouse deltas and release captured keys/buttons. */
void CL_AvfxSurfaceVolumes_InputBarrier(const char *reason);

/* In-binary asserting fixture (`avfx_surface_volumes_fixture`).  Every case
 * ASSERTS and the command ends with `SV_FIXTURE_RESULT|<cases>|<failures>` so a
 * runner can fail on it without reading prose. */
void CL_AvfxSurfaceVolumes_Fixture_f(void);

/* Map load / disconnect / demo seek: drop every map-keyed document and anchor.
 * A dirty draft is NEVER silently written by this path — saving is explicit. */
void CL_AvfxSurfaceVolumes_MapChanged(void);
/* The game directory is about to change: drop the old mod's document so it can
 * never be routed into the new mod. */
void CL_AvfxSurfaceVolumes_BeforeGamedirChange(void);

/* --- preset bundle bridge (consumed ONLY by the AVFX preset owner) ---------
 *
 * The cfg carries the sidecar reference as NON-EXECUTABLE metadata comments.
 * The preset owner parses them BEFORE `Cmd_ExecuteFile`, so no path and no
 * geometry can ever be executed, and hands them here one line at a time. */

/* Begin/end an explicit preset load context.  A reference offered outside a
 * context is rejected with one bounded error. */
void CL_AvfxSurfaceVolumes_BeginPresetLoad(q2sv_owner_t owner, int slot,
                                           const char *shipped_id);
/* The shipped-preset route is orchestrated by the AVFX preset owner
 * (`CL_AVFX_NoteShippedPresetText` in avfx.c), which stages BOTH surface
 * families as one transaction before `exec` runs the cfg. */
void CL_AvfxSurfaceVolumes_EnsureRegistered(void);
void CL_AvfxSurfaceVolumes_NotePresetReference(const char *line);
/* One `// q2sv-set 1 <count> <sha256>` family manifest line: the count and
 * hash of the canonical ordered reference block.  Count zero is a VALID
 * explicit empty dataset. */
void CL_AvfxSurfaceVolumes_NoteDatasetManifest(const char *line);
/* Returns false when the manifest does not validate against the noted
 * references; the old active dataset, document and descriptor then remain
 * untouched, and the caller must refuse the rest of the preset load. */
bool CL_AvfxSurfaceVolumes_EndPresetLoad(void);
/* Validation WITHOUT commitment (the context stays open), so the preset owner
 * can refuse a cross-family load while every old state is untouched. */
bool CL_AvfxSurfaceVolumes_ValidatePresetLoad(void);
/* Close the context committing NOTHING. */
void CL_AvfxSurfaceVolumes_AbortPresetLoad(void);

/* Stage ONE of the preset-save transaction (ADR 2026-08-13): clone the
 * COMPLETE active Authored Surface Dataset — every manifest map, including
 * maps not visited this session — into (owner, slot) as new immutable
 * generations, and return the cfg metadata block (`// q2sv-set` + ordered
 * references; count zero valid).  Capacity and source readability are
 * checked BEFORE the first write; nothing is silently truncated.  The caller
 * Z_Free()s *out_block and writes its cfg only on success. */
bool CL_AvfxSurfaceVolumes_CommitDatasetForPresetSave(q2sv_owner_t owner,
                                                      int slot,
                                                      char **out_block,
                                                      const char **why);

#endif /* AVFX_SURFACE_VOLUMES_H */
