/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_lab.c — Q2PRO-X 1.5 Network God, Network Lab.
 *
 * An explicitly armed, visibly SYNTHETIC training facility.  It is the only
 * component in the client permitted to introduce controlled delay, loss and
 * reorder, and it is never a normal optimization path:
 *
 *   - there is no archived `enabled` cvar; settings persist, arming does not;
 *   - it starts only from `network_lab_start` while Network God is at least
 *     in Diagnosis mode and the connection is active;
 *   - a remote server is refused unless the player explicitly allows it;
 *   - it stops on disconnect, generation change, error, overflow and shutdown;
 *   - while armed it owns the single transport delay stage, so it can never
 *     stack a second queue behind Ping Adaptation;
 *   - connectionless handshake / status / download traffic never reaches it,
 *     because the seam is the finalized connected netchan datagram.
 *
 * The deterministic impairment model and the bounded queue live in the pure
 * core (`ng_lab_*`), where one seed plus one event sequence is proven to
 * reproduce identical decisions.
 */

#include "client.h"
#include "network_god_internal.h"
#include "net_autoport.h"
#include "ping_adaptation.h"

/* Replay of one held incoming datagram through the ordinary connected-packet
 * path.  Defined in src/client/main.c next to CL_PacketEvent, which owns that
 * path; the Lab never re-implements a second parser. */
void CL_NetworkGod_LabReplayIncoming(const netadr_t *from, const void *data,
                                     size_t len);

/* ======================================================================
 * storage
 * ====================================================================== */

static void ng_lab_release_storage(void)
{
    if (ng.lab_out_entries) { Z_Free(ng.lab_out_entries); ng.lab_out_entries = NULL; }
    if (ng.lab_out_bytes)   { Z_Free(ng.lab_out_bytes);   ng.lab_out_bytes = NULL; }
    if (ng.lab_in_entries)  { Z_Free(ng.lab_in_entries);  ng.lab_in_entries = NULL; }
    if (ng.lab_in_bytes)    { Z_Free(ng.lab_in_bytes);    ng.lab_in_bytes = NULL; }
    ng.lab_out_q.entries = ng.lab_in_q.entries = NULL;
    ng.lab_out_q.bytes = ng.lab_in_q.bytes = NULL;
    ng_lab_queue_clear(&ng.lab_out_q);
    ng_lab_queue_clear(&ng.lab_in_q);
}

void NG_Lab_ReadConfig(void)
{
    cvar_t *c;

#define NG_LAB_READ(field, name, cast) \
    do { c = NG_Cvar(name); if (c) ng.lab_cfg.field = (cast)c->integer; } while (0)

    NG_LAB_READ(direction,      "cl_network_lab_direction",           ng_lab_direction_t);
    NG_LAB_READ(delay_ms,       "cl_network_lab_delay_ms",            int);
    NG_LAB_READ(jitter_ms,      "cl_network_lab_jitter_ms",           int);
    NG_LAB_READ(distribution,   "cl_network_lab_jitter_distribution", ng_lab_dist_t);
    NG_LAB_READ(loss_pct,       "cl_network_lab_loss_pct",            int);
    NG_LAB_READ(loss_model,     "cl_network_lab_loss_model",          ng_lab_loss_model_t);
    NG_LAB_READ(burst_mean,     "cl_network_lab_burst_mean",          int);
    NG_LAB_READ(reorder_pct,    "cl_network_lab_reorder_pct",         int);
    NG_LAB_READ(reorder_window, "cl_network_lab_reorder_window",      int);
    NG_LAB_READ(bandwidth_kbps, "cl_network_lab_bandwidth_kbps",      int);
    NG_LAB_READ(seed,           "cl_network_lab_seed",                uint32_t);
#undef NG_LAB_READ

    ng_lab_config_normalize(&ng.lab_cfg);
}

/* ======================================================================
 * emission
 * ====================================================================== */

static void ng_lab_emit_out(const ng_lab_entry_t *e, const void *data, void *user)
{
    netadr_t addr;

    (void)user;
    /* Corrective C6: replay the SAVED immutable identity - socket, address,
     * duplicate index/count and fragment flag - never the current netchan
     * state, which may have moved on while the datagram sat queued. */
    memset(&addr, 0, sizeof(addr));
    if (e->addr_len && e->addr_len <= sizeof(addr))
        memcpy(&addr, e->addr_blob, e->addr_len);
    /* Everything leaves through the ONE physical emission point, so the wire
     * timestamp keeps exactly one owner even while the Lab is armed. */
    CL_NetworkGod_WireSend((netsrc_t)e->sock, data, e->len, &addr,
                           e->sequence, e->dup_index, e->fragment);
}

static void ng_lab_emit_in(const ng_lab_entry_t *e, const void *data, void *user)
{
    netadr_t from;

    (void)user;
    /* Corrective C6: each queued incoming datagram carries its OWN source
     * address; the one mutable global from-slot is gone. */
    memset(&from, 0, sizeof(from));
    if (e->addr_len && e->addr_len <= sizeof(from))
        memcpy(&from, e->addr_blob, e->addr_len);
    /* The recursion guard makes the inner processor non-reentrant by
     * construction, so a replayed packet can never re-enter the Lab. */
    ng.lab_in_dispatching = true;
    CL_NetworkGod_LabReplayIncoming(&from, data, e->len);
    ng.lab_in_dispatching = false;
}

/* ======================================================================
 * transport stage
 * ====================================================================== */

static void ng_lab_stage(const netchan_datagram_t *dg)
{
    ng_lab_decision_t d;

    if (!ng.lab_armed || ng.lab_out_q.failed_open ||
        ng.lab_cfg.direction == NG_LAB_INCOMING) {
        CL_NetworkGod_WireSend(dg->sock, dg->data, dg->len, dg->address,
                               dg->outgoing_sequence, dg->dup_index, dg->fragment);
        return;
    }

    ng.lab_out_q.seen = ng_sat_add_u64(ng.lab_out_q.seen, 1u);
    d = ng_lab_decide(&ng.lab_out_model, &ng.lab_cfg,
                      (uint32_t)Sys_Milliseconds(), (uint32_t)dg->len);
    if (d.drop) {
        ng.lab_out_q.total_dropped = ng_sat_add_u64(ng.lab_out_q.total_dropped, 1u);
        return;                     /* deliberate, counted synthetic loss */
    }
    if (!d.delay_ms) {
        ng.lab_out_q.direct_normal = ng_sat_add_u64(ng.lab_out_q.direct_normal, 1u);
        CL_NetworkGod_WireSend(dg->sock, dg->data, dg->len, dg->address,
                               dg->outgoing_sequence, dg->dup_index, dg->fragment);
        return;
    }
    {
        ng_lab_meta_t meta = {
            .sock = (int)dg->sock,
            .addr = dg->address,
            .addr_len = (uint32_t)sizeof(*dg->address),
            .dup_index = (uint8_t)dg->dup_index,
            .dup_count = (uint8_t)dg->dup_count,
            .fragment = dg->fragment,
        };
        if (!ng_lab_queue_enqueue(&ng.lab_out_q, (uint32_t)Sys_Milliseconds(),
                                  d.delay_ms,
                                  d.reorder ? (uint64_t)d.reorder_skip : 0u,
                                  &meta, ng.generation, dg->outgoing_sequence,
                                  false, ng.endpoint_hash, dg->data,
                                  (uint32_t)dg->len)) {
            /* Overflow fails OPEN and LATCHES: the backlog is emitted in
             * order, this datagram follows it directly, and the Lab stops.
             * It never silently continues with an unknown subset. */
            ng.lab_out_q.overflow_count++;
            ng.lab_out_q.failed_open = true;
            ng.lab_out_q.overflow_trigger =
                ng_sat_add_u64(ng.lab_out_q.overflow_trigger, 1u);
            ng_lab_queue_flush_all(&ng.lab_out_q, ng_lab_emit_out, NULL);
            CL_NetworkGod_WireSend(dg->sock, dg->data, dg->len, dg->address,
                                   dg->outgoing_sequence, dg->dup_index,
                                   dg->fragment);
            ng.lab_out_q.overflow_released =
                ng_sat_add_u64(ng.lab_out_q.overflow_released, 1u);
            NG_Lab_Stop("outgoing queue overflow", false);
            return;
        }
    }
    ng.c_queue_copies++;
}

/* ======================================================================
 * incoming admission
 * ====================================================================== */

bool CL_NetworkGod_LabAdmitIncoming(const netadr_t *from, const void *data,
                                    size_t len)
{
    ng_lab_decision_t d;

    if (!CL_NetworkGod_Active() || !ng.lab_armed || ng.lab_in_dispatching ||
        ng.lab_in_q.failed_open)
        return false;
    if (ng.lab_cfg.direction == NG_LAB_OUTGOING)
        return false;
    if (cls.state < ca_active)
        return false;                   /* only connected sequenced traffic */
    if (!from || NG_EndpointHash(from) != ng.endpoint_hash)
        return false;                   /* exact endpoint, never base address */
    if (!len || len > NG_LAB_MAX_DATAGRAM)
        return false;

    ng.lab_in_q.seen = ng_sat_add_u64(ng.lab_in_q.seen, 1u);
    d = ng_lab_decide(&ng.lab_in_model, &ng.lab_cfg,
                      (uint32_t)Sys_Milliseconds(), (uint32_t)len);
    if (d.drop) {
        ng.lab_in_q.total_dropped = ng_sat_add_u64(ng.lab_in_q.total_dropped, 1u);
        return true;                    /* consumed as synthetic loss */
    }
    if (!d.delay_ms) {
        ng.lab_in_q.direct_normal = ng_sat_add_u64(ng.lab_in_q.direct_normal, 1u);
        return false;                   /* let the normal path run right now */
    }

    {
        ng_lab_meta_t meta = {
            .sock = (int)NS_CLIENT,
            .addr = from,
            .addr_len = (uint32_t)sizeof(*from),
            .dup_index = 0,
            .dup_count = 0,
            .fragment = false,
        };
        if (!ng_lab_queue_enqueue(&ng.lab_in_q, (uint32_t)Sys_Milliseconds(),
                                  d.delay_ms,
                                  d.reorder ? (uint64_t)d.reorder_skip : 0u,
                                  &meta, ng.generation,
                                  cls.netchan.incoming_sequence, true,
                                  ng.endpoint_hash, data, (uint32_t)len)) {
            /* Corrective C6 (TZ 5.1): incoming overflow is transactional -
             * latch, RELEASE the already accepted live-generation backlog in
             * order, let the trigger packet continue normally, then disarm.
             * Accepted bytes are never discarded. */
            ng.lab_in_q.overflow_count++;
            ng.lab_in_q.failed_open = true;
            ng.lab_in_q.overflow_trigger =
                ng_sat_add_u64(ng.lab_in_q.overflow_trigger, 1u);
            ng_lab_queue_flush_all(&ng.lab_in_q, ng_lab_emit_in, NULL);
            ng.lab_in_q.overflow_released =
                ng_sat_add_u64(ng.lab_in_q.overflow_released, 1u);
            NG_Lab_Stop("incoming queue overflow", false);
            return false;
        }
    }
    ng.c_queue_copies++;
    return true;
}

/* ======================================================================
 * pump and stop
 * ====================================================================== */

/* The earliest Lab delivery deadline, for the ONE client sleep clamp. */
unsigned CL_NetworkGod_LabNextDueIn(void)
{
    uint32_t a, b, now;

    if (!CL_NetworkGod_Active() || !ng.lab_armed)
        return UINT_MAX;
    now = (uint32_t)Sys_Milliseconds();
    a = ng_lab_queue_next_due_in(&ng.lab_out_q, now);
    b = ng_lab_queue_next_due_in(&ng.lab_in_q, now);
    if (b < a)
        a = b;
    return a == NG_NO_DEADLINE ? UINT_MAX : a;
}

void NG_Lab_Pump(void)
{
    uint32_t now;

    if (!CL_NetworkGod_Active() || !ng.lab_armed)
        return;
    now = (uint32_t)Sys_Milliseconds();
    /* A datagram from a dead generation is discarded, never delivered to the
     * new endpoint.  This is the only path that drops bytes on purpose and it
     * is not counted as synthetic loss. */
    ng_lab_queue_drop_generation(&ng.lab_out_q, ng.generation);
    ng_lab_queue_drop_generation(&ng.lab_in_q, ng.generation);
    ng_lab_queue_pump(&ng.lab_out_q, now, ng_lab_emit_out, NULL);
    ng_lab_queue_pump(&ng.lab_in_q, now, ng_lab_emit_in, NULL);
}

void NG_Lab_Stop(const char *reason, bool flush)
{
    if (ng.lab_draining)
        return; /* a replayed disconnect must not recursively free the queue */
    if (!ng.lab_armed) {
        ng_lab_release_storage();
        return;
    }
    ng.lab_draining = true;
    ng.lab_armed = false;
    CL_NetworkGod_TransportRequest(NG_STAGE_LAB, NULL);
    if (flush) {
        /* Queued, non-dropped packets are released in their original order. */
        ng_lab_queue_flush_all(&ng.lab_out_q, ng_lab_emit_out, NULL);
        ng_lab_queue_flush_all(&ng.lab_in_q, ng_lab_emit_in, NULL);
    }
    /* Drained packets still belong to the experiment, including their RTT.
     * Keep observation synthetic until the server ACKs a new clean command. */
    ng.lab_facts.clean_sequence = cls.netchan.outgoing_sequence;
    ng.lab_draining = false;
    ng_lab_release_storage();
    /* Resume Ping Adaptation only for the SAME still-valid generation. */
    CL_PingAdapt_ResumeAfterLab(ng.generation);
    Com_Printf("Network Lab stopped: %s\n", reason ? reason : "requested");
    ng.c_console_lines++;
    /* corrective C7: cl_network_lab_debug owns bounded transition logging —
     * one line per lifecycle transition, never per packet. */
    if (Cvar_VariableInteger("cl_network_lab_debug")) {
        Com_Printf("[netlab] transition: stopped (%s), flush=%d\n",
                   reason ? reason : "requested", flush ? 1 : 0);
        ng.c_console_lines++;
    }
}

/* ======================================================================
 * commands
 * ====================================================================== */

void NG_Lab_Start_f(void)
{
    cvar_t *c_remote = NG_Cvar("cl_network_lab_allow_remote");
    bool local;

    if (!CL_NetworkGod_Active()) {
        Com_Printf("Network Lab needs Network God in Diagnosis mode or higher.\n"
                   "Enable it in the Network God menu; the mode is never changed for you.\n");
        return;
    }
    if (cls.state != ca_active) {
        Com_Printf("Network Lab starts only on an active connection.\n");
        return;
    }
    if (ng.lab_armed) {
        Com_Printf("Network Lab is already armed.\n");
        return;
    }
    if (NetAutoPort_IsMode2Scanning()) {
        Com_Printf("Network Lab cannot start while the UDP port scan owns the connection.\n");
        return;
    }

    local = NG_IsLocalEndpoint(&cls.netchan.remote_address);
    if (!local && (!c_remote || !c_remote->integer)) {
        /* The cvar is NOT a confirmation: it only PERMITS asking (TZ 5.5). */
        Com_Printf("Network Lab refuses a remote server.\n"
                   "This tool INTENTIONALLY degrades gameplay with synthetic delay, "
                   "loss and reorder. If this server is yours, set "
                   "cl_network_lab_allow_remote 1 and confirm the warning in the "
                   "Network Lab menu page.\n");
        return;
    }

    NG_Lab_ReadConfig();
    /* Corrective C6 (TZ 5.5): EVERY arm — local included — goes through the
     * explicit confirmation modal.  Freeze the exact endpoint, generation
     * and the settings the dialog shows; OK revalidates them before arming. */
    ng.lab_start_pending.valid = true;
    ng.lab_start_pending.endpoint_hash = ng.endpoint_hash;
    ng.lab_start_pending.generation = ng.generation;
    ng.lab_start_pending.remote = !local;
    ng.lab_start_pending.cfg = ng.lab_cfg;
    Cbuf_AddText(&cmd_buffer, "ui_network_god_lab_confirm\n");
}

bool CL_NetworkGod_GetLabStartPending(bool *remote, int *delay_ms,
                                      int *loss_pct, int *reorder_pct)
{
    if (!ng.lab_start_pending.valid)
        return false;
    if (remote)      *remote = ng.lab_start_pending.remote;
    if (delay_ms)    *delay_ms = ng.lab_start_pending.cfg.delay_ms;
    if (loss_pct)    *loss_pct = ng.lab_start_pending.cfg.loss_pct;
    if (reorder_pct) *reorder_pct = ng.lab_start_pending.cfg.reorder_pct;
    return true;
}

void CL_NetworkGod_LabStartCancelled(void)
{
    ng.lab_start_pending.valid = false;
}

/* The modal's OK: revalidate the frozen identity (exact endpoint, same
 * generation, remote permission still granted, still connected, still not
 * armed) and only then arm.  Anything stale refuses and arms nothing. */
void CL_NetworkGod_LabStartConfirmed(void)
{
    cvar_t *c_remote = NG_Cvar("cl_network_lab_allow_remote");
    bool local;

    if (!ng.lab_start_pending.valid)
        return;
    ng.lab_start_pending.valid = false;
    if (!CL_NetworkGod_Active() || cls.state != ca_active || ng.lab_armed ||
        NetAutoPort_IsMode2Scanning() ||
        ng.endpoint_hash != ng.lab_start_pending.endpoint_hash ||
        ng.generation != ng.lab_start_pending.generation) {
        Com_Printf("Network Lab: the confirmed start is stale; nothing was armed.\n");
        return;
    }
    local = !ng.lab_start_pending.remote;
    if (!local && (!c_remote || !c_remote->integer)) {
        Com_Printf("Network Lab: remote permission was withdrawn; nothing was armed.\n");
        return;
    }
    ng.lab_cfg = ng.lab_start_pending.cfg;
    ng.lab_seed_used = ng.lab_cfg.seed ? ng.lab_cfg.seed
                                       : (uint32_t)(Sys_Milliseconds() | 1);

    ng.lab_out_entries = Z_TagMalloc(sizeof(ng_lab_entry_t) * NG_LAB_MAX_DATAGRAMS, TAG_GENERAL);
    ng.lab_out_bytes   = Z_TagMalloc(NG_LAB_MAX_BYTES, TAG_GENERAL);
    ng.lab_in_entries  = Z_TagMalloc(sizeof(ng_lab_entry_t) * NG_LAB_MAX_DATAGRAMS, TAG_GENERAL);
    ng.lab_in_bytes    = Z_TagMalloc(NG_LAB_MAX_BYTES, TAG_GENERAL);
    ng.c_allocations += 4;
    ng_lab_queue_init(&ng.lab_out_q, ng.lab_out_entries, ng.lab_out_bytes);
    ng_lab_queue_init(&ng.lab_in_q, ng.lab_in_entries, ng.lab_in_bytes);
    ng_lab_model_reset(&ng.lab_out_model, ng.lab_seed_used);
    ng_lab_model_reset(&ng.lab_in_model, ng.lab_seed_used ^ 0x5BD1E995u);

    /* Atomic ownership transition (TZ 5.4): stop new Ping Adaptation
     * admission and drain its accepted backlog IN ORDER before the Lab
     * stage activates — two independently pumped delay queues never stack. */
    CL_PingAdapt_SuspendForLab();
    NG_LabFactsBegin();
    ng.lab_armed = true;
    CL_NetworkGod_TransportRequest(NG_STAGE_LAB, ng_lab_stage);
    if (Cvar_VariableInteger("cl_network_lab_debug")) {
        Com_Printf("[netlab] transition: armed (seed %u, %s server)\n",
                   ng.lab_seed_used, local ? "local" : "remote");
        ng.c_console_lines++;
    }
    Com_Printf("NETWORK LAB ARMED - SYNTHETIC impairment is active on %s (seed %u).\n"
               "Everything the Doctor reports while this runs is marked synthetic.\n"
               "Use network_lab_stop to end it.\n",
               local ? "a local server" : "a REMOTE server", ng.lab_seed_used);
    ng.c_console_lines++;
}

/* Console parity for the confirmation (TZ 5.5): typing this is the same
 * explicit user act as pressing the modal's OK, and it funnels into the ONE
 * revalidated transaction.  Without a frozen pending start it does nothing. */
void NG_Lab_Confirm_f(void)
{
    if (!ng.lab_start_pending.valid) {
        Com_Printf("Network Lab: nothing is awaiting confirmation.\n");
        return;
    }
    CL_NetworkGod_LabStartConfirmed();
}

void NG_Lab_Stop_f(void)
{
    if (!ng.lab_armed) {
        Com_Printf("Network Lab is not armed.\n");
        return;
    }
    NG_Lab_Stop("network_lab_stop", true);
}

void NG_Lab_Info_f(void)
{
    Com_Printf("Network Lab: %s, seed %u, direction %d\n",
               ng.lab_armed ? "ARMED (SYNTHETIC)" :
               NG_LabObserving() ? "stopped (waiting for a clean command ACK; SYNTHETIC)" : "stopped",
               ng.lab_seed_used, ng.lab_cfg.direction);
    Com_Printf("  delay %d ms, jitter %d ms (distribution %d), "
               "loss %d%% (model %d, burst mean %d)\n",
               ng.lab_cfg.delay_ms, ng.lab_cfg.jitter_ms, ng.lab_cfg.distribution,
               ng.lab_cfg.loss_pct, ng.lab_cfg.loss_model, ng.lab_cfg.burst_mean);
    Com_Printf("  reorder %d%% window %d, bandwidth %d kbps\n",
               ng.lab_cfg.reorder_pct, ng.lab_cfg.reorder_window,
               ng.lab_cfg.bandwidth_kbps);
    Com_Printf("  outgoing: decided=%llu dropped=%llu delayed=%llu reordered=%llu "
               "queue=%u datagrams / %u bytes (peak %u / %u)\n",
               (unsigned long long)ng.lab_out_model.decided,
               (unsigned long long)ng.lab_out_q.total_dropped,
               (unsigned long long)ng.lab_out_model.delayed,
               (unsigned long long)ng.lab_out_model.reordered,
               ng.lab_out_q.count, ng.lab_out_q.byte_used,
               ng.lab_out_q.peak_count, ng.lab_out_q.peak_bytes);
    Com_Printf("  incoming: decided=%llu dropped=%llu delayed=%llu reordered=%llu "
               "queue=%u datagrams / %u bytes (peak %u / %u)\n",
               (unsigned long long)ng.lab_in_model.decided,
               (unsigned long long)ng.lab_in_q.total_dropped,
               (unsigned long long)ng.lab_in_model.delayed,
               (unsigned long long)ng.lab_in_model.reordered,
               ng.lab_in_q.count, ng.lab_in_q.byte_used,
               ng.lab_in_q.peak_count, ng.lab_in_q.peak_bytes);
    Com_Printf("  fail-open: outgoing=%d incoming=%d, overflow: %u / %u\n",
               ng.lab_out_q.failed_open, ng.lab_in_q.failed_open,
               ng.lab_out_q.overflow_count, ng.lab_in_q.overflow_count);
}
