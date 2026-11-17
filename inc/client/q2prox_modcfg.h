/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mod-config presets, ENGINE SEAM.
 *
 * All policy lives in the two pure cores
 * (common/q2prox_modcfg_catalog.c, common/q2prox_modcfg_runtime.c).
 * This header is only the glue the client needs: the tagged transaction
 * buffer, the provenance hooks, the activation seam and the typed API the
 * menu calls instead of stuffing console commands.
 */

#ifndef Q2PROX_MODCFG_H
#define Q2PROX_MODCFG_H

#include "common/q2prox_modcfg_catalog.h"
#include "common/q2prox_modcfg_runtime.h"

struct cmdbuf_s;

void Q2PROX_ModCfg_Init(void);
void Q2PROX_ModCfg_Shutdown(void);

/* Pumped once per client frame: ticks the tagged buffer's own wait counter,
 * drains it, and commits the generation when the segment is exhausted. */
void Q2PROX_ModCfg_Frame(void);

/* ------------------------------------------------------------------ */
/* Command-buffer seam                                                 */
/* ------------------------------------------------------------------ */

/* The buffer a nested `exec` must insert into: the tagged transaction buffer
 * while a preset lineage is executing, the main buffer otherwise. */
struct cmdbuf_s *Q2PROX_ModCfg_ExecTargetBuffer(void);

/*
 * Called from Cmd_ExecuteCommand once the line is tokenised.  Returns true
 * when the command must NOT run: either hard-blocked (one warning, no side
 * effect) or queued to run after the generation commits.  Everything else —
 * including unknown mod commands — runs normally.
 */
bool Q2PROX_ModCfg_FilterCommand(struct cmdbuf_s *buf);

/* True while `buf` is the tagged transaction segment of the live generation. */
bool Q2PROX_ModCfg_BufferIsOverlay(const struct cmdbuf_s *buf);
/* True while the CURRENT command belongs to the preset lineage. */
bool Q2PROX_ModCfg_InOverlayContext(void);
/* True for every transient profile mutation that managed-config writers must
 * never interpret as a persistent player edit (apply or rollback). */
bool Q2PROX_ModCfg_PersistenceSuppressed(void);

/* ------------------------------------------------------------------ */
/* Provenance hooks                                                    */
/* ------------------------------------------------------------------ */

/* `old_value` is NULL when the cvar did not exist yet. */
void Q2PROX_ModCfg_NoteCvarWrite(const char *name, const char *old_value,
                                 const char *new_value);
/* `old_binding` / `new_binding` NULL mean unbound. */
void Q2PROX_ModCfg_NoteBindWrite(int keynum, const char *old_binding,
                                 const char *new_binding);
/* `old_body` is NULL when the alias did not exist yet. */
void Q2PROX_ModCfg_NoteAliasWrite(const char *name, const char *old_body);

/* What an automatic writer must serialise.  Returns true and fills
 * `*out_value` (NULL = the key must not be written at all) when the key is
 * overlay-owned; false means "use the live value". */
bool Q2PROX_ModCfg_CvarWriteValue(const char *name, const char **out_value);
bool Q2PROX_ModCfg_BindWriteValue(int keynum, const char **out_binding);

/* ------------------------------------------------------------------ */
/* Activation seam                                                     */
/* ------------------------------------------------------------------ */

/* After CL_Init, before the late `+map` / `+connect` / `client_start`. */
void Q2PROX_ModCfg_StartupActivate(void);

/* Called before the filesystem writes or reloads configs for another target.
 * Reveals the old profile's baseline while its ownership is still intact. */
void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir);

/*
 * The filesystem finished switching to `gamedir` and the managed Q2PRO-X
 * targets have been re-read.  Applies that mod's default exactly once per
 * target generation.  `demo_driven` suppresses automatic application.
 */
void Q2PROX_ModCfg_TargetChanged(const char *gamedir, bool demo_driven);

/* ------------------------------------------------------------------ */
/* Typed API for the menu (no console-command stuffing)                */
/* ------------------------------------------------------------------ */

const q2px_modcfg_catalog_t *Q2PROX_ModCfg_Catalog(void);
/* The mod the player is in right now, and whether it is one we manage. */
bool Q2PROX_ModCfg_CurrentTarget(q2px_modcfg_target_t *out);

q2px_modcfg_result_t Q2PROX_ModCfg_SaveSlot(q2px_modcfg_target_t target,
                                            int slot, const char *name,
                                            const char *path,
                                            const char **out_reason);
/* Capture the effective live settings into one of slots 5..8.  Only the
 * active mod can be captured; the path is Q2PRO-X-owned and deterministic. */
q2px_modcfg_result_t Q2PROX_ModCfg_SaveSnapshot(q2px_modcfg_target_t target,
                                                int slot, const char *name,
                                                const char **out_reason);
q2px_modcfg_result_t Q2PROX_ModCfg_RenameSlot(q2px_modcfg_target_t target,
                                              int slot, const char *name,
                                              const char **out_reason);
q2px_modcfg_result_t Q2PROX_ModCfg_ClearSlot(q2px_modcfg_target_t target,
                                             int slot, const char **out_reason);
q2px_modcfg_result_t Q2PROX_ModCfg_SetDefault(q2px_modcfg_target_t target,
                                              int slot, const char **out_reason);
/* Explicit "load now": only for the mod that is actually active. */
q2px_modcfg_result_t Q2PROX_ModCfg_LoadSlot(q2px_modcfg_target_t target,
                                            int slot, const char **out_reason);

/* Does the slot's file exist right now?  The menu marks a missing file
 * instead of silently clearing the assignment. */
bool Q2PROX_ModCfg_SlotFileExists(q2px_modcfg_target_t target, int slot,
                                  const char **out_reason);

#endif /* Q2PROX_MODCFG_H */
