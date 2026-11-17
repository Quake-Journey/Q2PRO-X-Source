/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * live_item_timer_auth.h — authorization layer for AUTOMATIC own-pickup item
 * timers (TZ tz_2026-07-13_q2prox_1_5_live_timer_server_authorization.md §3.1).
 *
 * This module owns ONLY the decision "may automatic own-pickup timers start on
 * the current connection?".  It never touches manual `it_start`/bind timers, the
 * common tick/sound loop, or the HUD — those work on every server regardless of
 * this module (TZ §0.2).  Precedence (TZ §2):
 *   user off > auto-not-requested > loopback-allow > server sv_allow_timers >
 *   signed website policy > fail-closed deny.
 * Manual timers are unaffected in every state.
 */

#pragma once

#include <stdbool.h>

#include "common/net/net.h"   /* netadr_t (relies on shared.h already included) */

/* Lifecycle (hooked from the client init/frame/shutdown pump). */
void LiveITAuth_Init(void);
void LiveITAuth_Shutdown(void);
void LiveITAuth_Frame(void);

/* Drop all state for a new connection generation (CL_ClearState / disconnect /
 * reconnect / endpoint change).  A later allow never leaks across this. */
void LiveITAuth_ResetConnection(void);

/* Feed a validated server `status` infostring back to the auth state machine.
 * Ignored unless it belongs to the current connection + a pending auth probe. */
void LiveITAuth_OnServerStatus(const netadr_t *from, const char *infostring);

/* Client connectionless transport hook used by the auth state machine. */
void CL_TimerAuthSendStatus(const netadr_t *adr);

/* THE gate: true iff automatic own-pickup timer creation is currently allowed.
 * Gates exactly the two auto-start sites; never gates manual creation. */
bool LiveITAuth_AutoAllowed(void);

/* Short machine name of the current decision state (for it_info / cl_it_debug). */
const char *LiveITAuth_StateName(void);

/* Human decision-source category for it_info: user/local/server/site/failure. */
const char *LiveITAuth_DecisionSource(void);

/* it_info detail dump (endpoint, matched description, generation, pending origin).
 * Prints localized lines; also states that manual timers remain available. */
void LiveITAuth_PrintInfo(void);
