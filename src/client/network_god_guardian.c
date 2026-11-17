/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_guardian.c — Q2PRO-X 1.5 Network God, Connection Guardian.
 *
 * The classifier and the backoff live in the pure core (`ng_guard_*`), which
 * is where the forbidden-reason matrix is exhaustively tested.  This file is
 * the thin CLIENT driver: it gathers the exact situation, asks the core, and
 * — only on NG_GUARD_OK — reuses the EXISTING connect state machine through
 * the ordinary `reconnect` command.
 *
 * It never creates a second socket owner, never bypasses a rejection and
 * never acts on ordinary jitter or a local stall.  A user disconnect, a
 * server kick / ban / password / full, loading, demo playback, an armed
 * Network Lab and a NetAutoPort scan all latch it out of the incident.
 */

#include "client.h"
#include "network_god_internal.h"
#include "net_autoport.h"

void NG_Guardian_Tick(uint32_t now)
{
    cvar_t *c_master   = NG_Cvar("cl_network_god_guardian");
    cvar_t *c_auto     = NG_Cvar("cl_network_god_auto_guardian");
    cvar_t *c_silence  = NG_Cvar("cl_network_god_guardian_silence_ms");
    cvar_t *c_attempts = NG_Cvar("cl_network_god_guardian_attempts");
    cvar_t *c_backoff  = NG_Cvar("cl_network_god_guardian_backoff_ms");
    cvar_t *c_debug    = NG_Cvar("cl_network_god_guardian_debug");
    ng_guard_input_t in;
    ng_guard_verdict_t v;
    ng_guard_state_t before;

    if (!c_master || !c_auto || !c_silence || !c_attempts || !c_backoff)
        return;

    memset(&in, 0, sizeof(in));
    in.now = now;
    in.generation = ng.generation;
    in.endpoint_hash = ng.endpoint_hash;
    /* The manual master, or Automatic mode WITH the separate permission. */
    in.enabled = CL_NetworkGod_Active() &&
                 (c_master->integer != 0 ||
                  (ng.mode == NG_MODE_AUTOMATIC && c_auto->integer != 0));
    in.connected = (cls.state >= ca_connected) &&
                   !CL_NetworkGod_DemoPlaybackNow();
    in.event_loop_healthy = !ng.stall.active;
    in.silence_ms = now - ng.last_authoritative_at;
    in.configured_threshold =
        (uint32_t)ng_clamp_int(c_silence->integer, 0, 30000);
    if (in.configured_threshold && in.configured_threshold < 1000u)
        in.configured_threshold = 1000u;
    in.cadence_ms = ng.recv.frame_unit_ms;
    in.rtt_ms = ng.real_current_ms;
    in.user_action = ng.guard_user_action;
    in.server_reject = ng.guard_server_reject;
    in.loading = (cls.state > ca_disconnected && cls.state < ca_active);
    in.demo = CL_NetworkGod_DemoPlaybackNow();
    in.local_stall = ng.stall.active;
    in.lab_armed = ng.lab_armed;
    in.autoport_scanning = NetAutoPort_IsMode2Scanning();
    in.max_attempts = (uint32_t)ng_clamp_int(c_attempts->integer, 1, 10);
    in.initial_backoff_ms = (uint32_t)ng_clamp_int(c_backoff->integer, 250, 10000);

    before = ng.guardian.state;
    v = ng_guard_tick(&ng.guardian, &in);

    if (c_debug && c_debug->integer && before != ng.guardian.state)
        Com_Printf("[netgod/guardian] state %d -> %d, verdict %s, silence %u ms, "
                   "threshold %u ms\n", before, ng.guardian.state,
                   ng_guard_verdict_name(v), in.silence_ms,
                   ng_guard_threshold_ms(&in));

    if (v != NG_GUARD_OK)
        return;

    /* Same endpoint only, through the existing connect state machine. */
    ng_guard_on_attempt(&ng.guardian, &in);
    ng.c_reconnects++;
    Com_Printf("Network God: connection silent for %u ms, recovery attempt %u of %u.\n",
               in.silence_ms, ng.guardian.attempts, in.max_attempts);
    ng.c_console_lines++;
    Cbuf_AddText(&cmd_buffer, "reconnect\n");
}
