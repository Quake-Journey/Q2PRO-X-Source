/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Client half of local-SP Snake combat: the LOCAL-SP GATE, the Service Epoch
 * codec, and the private outcome sink.  It owns no gameplay decision at all —
 * it proposes bounded Combat Poses and applies authoritative outcomes to the
 * renderer.  Everything it sends is untrusted input on the far side.
 */

#pragma once

#include "common/q2prox_snake_combat.h"

/* Eager client-side registration.  The cvars must exist before any preset
 * schema dump, custom-preset write or menu open, so this is called from the
 * same client startup block as the other cl_sp_avfx_* controls, never lazily
 * from a draw path. */
void CL_Q2PX_SnakeCombat_RegisterCvars(void);
void CL_Q2PX_SnakeCombat_RegisterCommands(void);

/* Reset Wildlife: every combat control returns to its own registered default,
 * so the reset can never drift from the registration schema. */
void CL_Q2PX_SnakeCombat_ResetCvars(void);

/* One client frame of combat service, called from the AVFX frame build after
 * the Surface Materials snapshot has been published.  Zero work — not one
 * command, not one candidate scan — while any gate is closed. */
void CL_Q2PX_SnakeCombat_Frame(void);

/* Withdraw the session: map change, disconnect, demo start, master off,
 * renderer restart.  Both sides invalidate atomically. */
void CL_Q2PX_SnakeCombat_Clear(const char *reason);

/* The private, non-console outcome sink reached from the server through the
 * Q2PX_SNAKE_COMBAT_API_V1 extension.  Returns false when the record is not
 * for the current session. */
/* Interest points published by the authoritative side this tick (nearby
 * monster centres).  Stored verbatim and forwarded to the renderer's candidate
 * request; it is a SELECTION hint and never touches damage or steering. */
void CL_Q2PX_SnakeCombat_Interest(const float (*points)[3], int count);

bool CL_Q2PX_SnakeCombat_Outcome(const q2px_snake_outcome_t *outcome);

/* True while a validated local-SP combat session is live.  Used by the menu
 * availability metadata and the diagnostic. */
bool CL_Q2PX_SnakeCombat_SessionLive(void);
