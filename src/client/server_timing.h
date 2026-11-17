/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * server_timing.h - Q2PRO-X 1.6 Beta 12.1: the ONE owner of the server
 * snapshot clock (DosZone exact-v1, 10/20/30/40/50/60 Hz).
 *
 * Owns: the opt-in master (cl_serverfps_adapt), the request sent to the
 * server, validation of the server's answers, the snapshot clock
 * (cl.servertime / cl.prevservertime / cl.frametime_inv / serverdelta), the
 * per-frame time stamps, the rate-change notification, the per-connection
 * console summary and the protocol_info lines.
 *
 * Consumers never reread cvars or recompute times: they call the getters
 * below or subscribe to the rate-change notification.
 */

#ifndef SERVER_TIMING_H
#define SERVER_TIMING_H

#include "server_timing_core.h"

typedef struct {
    int     rate_hz;        /* acknowledged snapshot rate (10 = legacy default) */
    int     div;            /* snapshots per 10 Hz key frame */
    bool    exact;          /* exact-v1 clock */
} st_rate_t;

/* Called once per REAL change of rate or clock mode (never for a duplicate
 * acknowledgement), after the new clock is in place. */
typedef void (*st_rate_change_fn)(const st_rate_t *before, const st_rate_t *after);

void        CL_ServerTiming_Init(void);
bool        CL_ServerTiming_Subscribe(st_rate_change_fn fn);

/* lifecycle */
void        CL_ServerTiming_OnServerData(void);     /* after the 10 Hz defaults */
void        CL_ServerTiming_OnDisconnect(void);

/* negotiation: `force` re-sends even an unchanged request (CL_Begin) */
void        CL_ServerTiming_SendRequest(bool force);
void        CL_ServerTiming_UpdaterateChanged(cvar_t *self);
int         CL_ServerTiming_CommandPacketFloor(int command_rate);
void        CL_ServerTiming_ParseSetting(int index, int value);

/* the clock */
void        CL_ServerTiming_AcceptFrame(void);      /* from CL_DeltaFrame */
int         CL_ServerTiming_FrameTime(int frame_number);
bool        CL_ServerTiming_PairOnOneClock(void);    /* oldframe+frame on one clock */
int         CL_ServerTiming_Div(void);
float       CL_ServerTiming_NominalIntervalMs(void);
int         CL_ServerTiming_StatePairMs(void);      /* servertime - prevservertime */
unsigned    CL_ServerTiming_Epoch(void);
void        CL_ServerTiming_GetRate(st_rate_t *out);

/* per client frame: bounded waits, the summary line, the sv_fps probe */
void        CL_ServerTiming_Frame(void);
void        CL_ServerTiming_OnServerStatus(const netadr_t *from, const char *info);

/* protocol_info */
void        CL_ServerTiming_PrintInfo(bool ru);

/* implemented in main.c next to the other request-router probes */
void        CL_ServerTimingSendStatus(const netadr_t *adr);

#endif /* SERVER_TIMING_H */
