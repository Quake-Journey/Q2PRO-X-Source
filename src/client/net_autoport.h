/*
 * Q2PRO-X net_clientport auto-probe — public interface.
 *
 * Sends a few bounded `getchallenge` probes through candidate client UDP
 * source ports, measures RTT, then optionally applies the best port for
 * the real connect. See net_autoport.c for the state machine and the TZ
 * documents `tz_net_clientport_autoprobe*.md` for product shape.
 */
#ifndef Q2PROX_NET_AUTOPORT_H
#define Q2PROX_NET_AUTOPORT_H

#include "shared/shared.h"
#include "common/net/net.h"

void NetAutoPort_Init(void);

/* Per-frame driver — ticks candidate timers, advances state machine. */
void NetAutoPort_Frame(void);

/* Called from CL_ConnectionlessPacket as early as possible, before any
 * normal handler runs. If true is returned, the packet has been consumed
 * as an autoport probe reply and the caller must not process it further. */
bool NetAutoPort_ObserveOOB(const char *first_token, const netadr_t *from);

/* Called from CL_ClearState / CL_Disconnect etc. to reset the state
 * machine and restore the original net_clientport if a probe was mid-run. */
void NetAutoPort_Reset(void);

/* Pre-connect entry point. Called from CL_Connect_f before it flips
 * cls.state to ca_challenging. Returns true if the autoport module is
 * taking control of the connect attempt — in that case the caller must
 * not proceed with the normal connect flow; the autoport module will
 * call CL_Connect_ResumeAfterProbe() once its probe phase is done.
 *
 * `force_mode_1` is set by the `connect_autoport` command so that a
 * pre-connect probe runs regardless of the cvar mode.
 */
bool NetAutoPort_BeginPreConnect(const netadr_t *target, bool force_mode_1);

/* True while mode 2 is actively scanning (SETTLE or SAMPLE phase).
 * Cleared on finish / abort / disconnect. */
bool NetAutoPort_IsMode2Scanning(void);

/* Q2PRO-X 1.5 — completion of the live mode-2 scan as 0..100, or -1 when no
 * scan is running.  Ping adaptation stands down for the whole scan, so its
 * HUD row shows this instead of measurements that would be meaningless: the
 * user can see how long the wait still is rather than guessing whether the
 * feature broke.  Cheap: reads counters the scan already maintains. */
int NetAutoPort_Mode2ScanPercent(void);

/* Q2PRO-X 1.5 — the narrow immutable RESULT of the last completed run.
 *
 * Scan state and percentage alone are not enough for a consumer that has to
 * explain WHAT the scan concluded, and reading this module's private state or
 * parsing its console output is forbidden.  `mode` is 0 when no run has ever
 * finished, `port` is -1 when no winner was applied, `rtt_ms` is -1 when it is
 * unknown, and `reason` is a short stable phrase.  Cheap: plain field copies.
 */
void NetAutoPort_GetResult(int *out_mode, int *out_port, int *out_rtt_ms,
                           char *out_reason, size_t reason_size);

/* Draws the blinking on-screen "AUTO-PORT SCAN" indicator when mode 2
 * is active and cl_net_clientport_autoprobe_indicator is on. Safe to
 * call every 2D-draw frame; no-op when not scanning or disabled. */
void NetAutoPort_DrawIndicator(int hud_width, int hud_height, qhandle_t font);

#endif /* Q2PROX_NET_AUTOPORT_H */
