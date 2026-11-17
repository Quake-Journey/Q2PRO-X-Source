/*
 * ping_adaptation.h — Q2PRO-X 1.5 Ping adaptation / Адаптация пинга.
 *
 * A default-off client subsystem that raises the local player's EFFECTIVE
 * gameplay ping to an absolute target while preserving packet bytes, packet
 * order and packet delivery.
 *
 * What it is:
 *   - Manual    — one absolute target RTT, any mod, loopback included.
 *   - Automatic — Range (a stable random target inside a band) or Players
 *                 (follow the active opposing roster on OpenTDM / OpenFFA).
 *
 * What it is NOT: a packet-loss simulator, a jitter generator, a bandwidth
 * limiter, an incoming-snapshot delay, a thread sleep, or a replacement for
 * LagHax.
 *
 * The delay is produced by FIFO-delaying complete, already-serialized client
 * netchan datagrams at the netchan send adapter (see inc/common/net/chan.h).
 * Nothing upstream of that seam changes: usercmd generation, fixedmove
 * cadence, checksums, deltas and packet bytes are untouched.
 *
 * Two clocks are kept deliberately separate.  `cls.measure.ping` stays the
 * EFFECTIVE RTT, so LagHax, weapon/player prediction and the netgraph treat
 * the adapted latency exactly as if the network had produced it.  The
 * controller runs on a private REAL RTT measured from actual wire emission —
 * feeding it the effective value would make it chase its own injected delay.
 *
 * Mode 0 is a genuine fast path: no adapter, no queue, no allocation, no
 * probe, no roster scan and no change to send cadence or packet bytes.
 */

#ifndef Q2PROX_PING_ADAPTATION_H
#define Q2PROX_PING_ADAPTATION_H

#include "client.h"
#include "ping_adaptation_core.h"

typedef enum {
    PA_RESET_NEW_NETCHAN,   /* connect / disconnect: connection generation  */
    PA_RESET_WORLD,         /* CL_ClearState: new world on the same session */
    PA_RESET_USER           /* the ping_adapt_reset command                 */
} ping_adapt_reset_reason_t;

typedef enum {
    PA_ROSTER_NONE = 0,
    PA_ROSTER_OPENTDM,
    PA_ROSTER_OPENFFA
} pa_roster_kind_t;

/* One cached, read-only view of the whole subsystem.  The LagHax row and
 * ping_adapt_info both read this; neither ever walks the queue or the
 * roster itself, so drawing costs one struct copy. */
typedef struct {
    pa_mode_t        requested_mode;
    pa_auto_source_t source;
    pa_status_t      status;
    const char      *compact_label;     /* off/manual/auto-range/...        */

    bool  real_ready;
    int   real_rtt_ms;                  /* -1 when not ready                */
    int   real_samples;
    int   effective_rtt_ms;             /* cls.measure.ping, -1 if unknown  */
    int   target_ms;                    /* -1 when no target applies        */
    int   delay_ms;
    bool  capped;

    /* Effective (normalized) configuration actually in force. */
    int   cfg_manual_ms;
    int   cfg_range_min_ms;
    int   cfg_range_max_ms;
    int   cfg_offset_ms;
    int   cfg_min_difference_ms;
    int   cfg_max_ms;
    int   cfg_interval_ms;

    pa_roster_kind_t roster;
    bool  roster_supported;
    bool  local_active;
    int   local_slot;
    char  local_team[32];
    bool  cohort_ready;
    int   peer_count;
    int   peer_mean_ms;
    unsigned status_age_ms;             /* age of newest accepted status    */
    unsigned roster_age_ms;
    /* Milliseconds until the next target/roster evaluation, so the HUD can
     * show the transition dynamics instead of a value that changes without
     * warning. 0 while an evaluation is due this frame. */
    unsigned next_eval_ms;

    bool     attached;
    unsigned queue_count;
    unsigned queue_bytes;
    unsigned queue_oldest_ms;
    unsigned queue_next_due_ms;         /* PA_NO_DEADLINE when empty        */
    uint64_t total_enqueued;
    uint64_t total_released;
    unsigned fail_open_count;
    unsigned introduced_drops;
    unsigned introduced_reorders;

    unsigned generation;
    bool     autoport_scanning;

    /* Structural off-state proof (TZ 19.5). All zero while mode is 0. */
    uint64_t adapter_calls;
    uint64_t queue_copies;
    uint64_t status_probes;
    uint64_t players_probes;
    uint64_t roster_evaluations;
} ping_adapt_snapshot_t;

/* ---- lifecycle ---------------------------------------------------- */

void CL_PingAdapt_Init(void);
void CL_PingAdapt_Shutdown(void);
void CL_PingAdapt_Reset(ping_adapt_reset_reason_t reason);
void CL_PingAdapt_Frame(unsigned now_ms);
bool CL_PingAdapt_GetSnapshot(ping_adapt_snapshot_t *out);

/* ---- transport seam ----------------------------------------------- */

/* Release every datagram whose deadline has arrived.  Called from the client
 * event loop before NET_GetPackets() and again right after CL_SendCmd(). */
void CL_PingAdapt_Pump(void);

/* Clamp the client loop's next sleep/yield so a menu or low-FPS frame limit
 * cannot quantize a configured delay into frame-sized steps. */
unsigned CL_PingAdapt_ClampSleep(unsigned msec);

/* corrective C6 (TZ 5.4): atomic PA<->Lab ownership transition */
void CL_PingAdapt_SuspendForLab(void);
void CL_PingAdapt_ResumeAfterLab(unsigned expected_generation);

/* A brand-new client netchan exists: start a new connection generation. */
void CL_PingAdapt_OnNetchanSetup(void);

/* Emit the whole backlog in FIFO order and go back to direct sending.  Used
 * before the disconnect datagram so no queued packet is ever discarded, and
 * before the netchan is closed. */
void CL_PingAdapt_DrainAndDetach(void);

/* ---- narrow observation callbacks owned by existing parsers -------- */

void CL_PingAdapt_OnAcknowledge(unsigned sequence, unsigned now_realtime);
void CL_PingAdapt_OnCurrentServerStatus(const netadr_t *from,
                                        const serverStatus_t *status,
                                        unsigned request_generation);
/* Tag asynchronous status requests with the current connection generation.
 * A reply issued by a previous connection to the same endpoint must never
 * seed the new session's opponent RTTs. */
unsigned CL_PingAdapt_RequestGeneration(void);
/* Returns true when the line was an exact internal probe response line that
 * this subsystem consumed.  Anything unrecognised returns false and stays
 * fully visible to the user. */
bool CL_PingAdapt_OnServerPrint(int level, const char *text);
void CL_PingAdapt_OnServerLayout(const char *layout);

/* The user forwarded a console command to the server.  Lets an internal
 * roster probe stand aside instead of swallowing the user's own output. */
void CL_PingAdapt_OnUserForward(const char *command);

/* Silent connectionless `status` probe to the current server, tagged so the
 * reply routes here and is never printed.  Implemented in main.c next to the
 * other request-router probes; loopback is allowed. */
void CL_PingAdaptSendStatus(const netadr_t *adr);

#endif /* Q2PROX_PING_ADAPTATION_H */
