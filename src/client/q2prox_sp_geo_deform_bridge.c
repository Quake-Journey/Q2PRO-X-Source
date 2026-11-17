/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.4 SP Mutators P2G-A S1 — client-side bridge for the
 * refresh-owned BSP geometry deformation evaluator.
 *
 * The deformation module proper lives in
 *   src/refresh/q2prox_sp_geo_deform.c
 *
 * Refresh-side TUs do not include src/client/client.h (only the
 * public inc/client/client.h, which does not extern `cl` / `cls`).
 * The single SP-only gate check is therefore exposed as one client-
 * side function and called via an `extern` declaration on the refresh
 * side — same pattern used by the CL_AVFX_* bridges.
 *
 * Codex Q3 binding decision: do NOT enable deformation in demo
 * playback by default; gate also rejects multiplayer and no-level
 * states.  The renderer may ask this gate while BSP data is being
 * loaded, before cls.state reaches ca_active, so "level exists" is
 * treated as ca_loading/ca_precached/ca_active plus local SP server.
 */

#include "client.h"
#include "server/server.h"   /* server_state_t enum (ss_game) — sv_running
                                cvar integer matches this enum. */

/* Return values match the q2px_cl_gate_t enum mirrored on the refresh
 * side.  Kept as plain int to keep the prototype trivial. */
enum {
    Q2PX_CL_GATE_OK = 0,
    Q2PX_CL_GATE_NOT_IN_LEVEL = 1,
    Q2PX_CL_GATE_DEMO_PLAYBACK = 2,
    Q2PX_CL_GATE_MULTIPLAYER = 3,
};

int CL_SpGeoDeform_ClientGate(void)
{
    if (cls.state < ca_loading || cls.state > ca_active)
        return Q2PX_CL_GATE_NOT_IN_LEVEL;
    if (cls.demo.playback)
        return Q2PX_CL_GATE_DEMO_PLAYBACK;

    /* S1.1 hotfix 2026-05-19: switching `deathmatch 1; map q2dm1`
     * doesn't necessarily change `cl.maxclients` (the server keeps
     * whatever maxclients was set globally, often 1).  A pure
     * `maxclients > 1` gate therefore lets DM sessions through.
     *
     * Real "local single player" signal is:
     *   - we're running a local server (`sv_running` cvar == ss_game);
     *   - that server's `deathmatch` / `coop` cvars are zero.
     *
     * Anything else — remote connection, demo, dedicated client, or
     * locally-hosted DM/coop — is rejected as multiplayer.  Pattern
     * mirrors src/client/demo.c / demo_player_overlay.c which use
     * `sv_running->integer == ss_broadcast` for an adjacent check. */
    if (!sv_running || sv_running->integer != ss_game)
        return Q2PX_CL_GATE_MULTIPLAYER;
    if (((int)Cvar_VariableValue("deathmatch")) != 0)
        return Q2PX_CL_GATE_MULTIPLAYER;
    if (((int)Cvar_VariableValue("coop")) != 0)
        return Q2PX_CL_GATE_MULTIPLAYER;
    /* maxclients defensive check — a host that explicitly raised
     * maxclients above 1 (e.g. local coop without setting `coop 1`)
     * still counts as multiplayer for visual mutator purposes. */
    if (cl.maxclients > 1)
        return Q2PX_CL_GATE_MULTIPLAYER;
    return Q2PX_CL_GATE_OK;
}
