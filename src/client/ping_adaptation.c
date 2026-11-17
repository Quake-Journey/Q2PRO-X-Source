/*
 * ping_adaptation.c — Q2PRO-X 1.5 Ping adaptation / Адаптация пинга.
 *
 * Client wiring around the engine-free logic in ping_adaptation_core.c:
 * cvars, menu-visible controls, the netchan datagram adapter, the raw-RTT
 * observation, the OpenTDM / OpenFFA roster adapters, the current-server
 * status probe coordinator and the cached diagnostics snapshot.
 *
 * Every invariant that can be expressed without the engine lives in the core
 * and is exercised directly by tools/ping_adapt_core_test.c.  This file is
 * deliberately the thin, boring half.
 *
 * Contract summary (closed full text: doc/archive/specifications/tz_2026-07-28_q2prox_1_5_ping_adaptation.md):
 *   - absolute target, never `real + setting`;
 *   - zero introduced drops, zero introduced reorders, zero byte rewriting;
 *   - fail closed: an uncertain roster means no artificial delay, never a
 *     guessed mean;
 *   - mode 0 does no work at all.
 */

#include "client.h"
#include "ping_adaptation.h"
#include "network_god.h"
#include "net_autoport.h"
#include "opentdm_team_hud.h"

#include <limits.h>

/* The adapter copies whole datagrams out of the netchan's stack buffer, so
 * the core's payload bound must never drift below the engine's. */
#if PA_MAX_DATAGRAM < MAX_PACKETLEN
#error "PA_MAX_DATAGRAM is smaller than MAX_PACKETLEN"
#endif

#define PA_CVAR (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)

/* Per-peer ping history: a small median rejects one bad status sample
 * without discarding a genuinely high-ping opponent, who is part of the
 * requested mean by definition. */
#define PA_PEER_PING_WINDOW     5

/* OpenFFA internal roster probe budgets (TZ 12.5 / 12.7). */
#define PA_FFA_PROBE_WINDOW_MS      3000
#define PA_FFA_PROBE_MIN_GAP_MS     3000
#define PA_FFA_PROBE_SAFETY_MS      30000
#define PA_FFA_MAX_ROWS             MAX_CLIENTS

/* How long a user-issued `players` suppresses internal consumption. */
#define PA_USER_PLAYERS_GUARD_MS    6000

/* ======================================================================
 * cvars
 * ====================================================================== */

static cvar_t *cl_ping_adapt_mode;
static cvar_t *cl_ping_adapt_manual_ms;
static cvar_t *cl_ping_adapt_auto_source;
static cvar_t *cl_ping_adapt_range_min_ms;
static cvar_t *cl_ping_adapt_range_max_ms;
static cvar_t *cl_ping_adapt_check_interval_ms;
static cvar_t *cl_ping_adapt_offset_ms;
static cvar_t *cl_ping_adapt_min_difference_ms;
static cvar_t *cl_ping_adapt_max_ms;
static cvar_t *cl_ping_adapt_debug;

/* ======================================================================
 * module state
 * ====================================================================== */

typedef struct {
    bool     present;       /* the slot exists in the current roster        */
    bool     active;        /* playing, not a spectator                     */
    bool     opposing;      /* eligible member of the reference cohort      */
    char     name[MAX_CLIENT_NAME];
    char     team[32];
    int      pings[PA_PEER_PING_WINDOW];
    int      ping_count;
    int      ping_head;
    unsigned ping_time;     /* cls.realtime of the newest ping sample       */
} pa_peer_t;

typedef struct {
    bool                initialized;

    /* transport */
    bool                attached;
    unsigned            generation;
    pa_queue_t          queue;
    pa_qentry_t        *entries;
    unsigned char      *bytes;
    bool                fail_open;

    /* controller */
    pa_config_t         cfg;            /* normalized, refreshed per frame  */
    pa_range_episode_t  range;
    pa_rtt_filter_t     rtt;
    pa_result_t         result;
    unsigned            last_eval_ms;
    bool                was_active;     /* for episode-boundary detection   */

    /* roster */
    pa_roster_kind_t    roster;
    bool                roster_supported;
    bool                cohort_ready;
    int                 peer_count;
    int                 peer_mean_ms;
    int                 local_slot;
    bool                local_active;
    char                local_team[32];
    unsigned            roster_stamp;   /* cls.realtime of last rebuild     */
    pa_peer_t           peers[MAX_CLIENTS];

    /* status probe coordination */
    unsigned            status_probe_at;
    unsigned            status_stamp;   /* newest accepted status reply     */
    bool                status_pending;

    /* OpenFFA `players` probe */
    bool                ffa_confirmed;
    bool                ffa_probe_pending;
    bool                ffa_collecting;
    bool                ffa_has_address;
    bool                ffa_ambiguous;
    unsigned            ffa_probe_at;
    unsigned            ffa_roster_at;
    unsigned            ffa_rows;
    bool                ffa_seen[MAX_CLIENTS];
    bool                ffa_spect[MAX_CLIENTS];
    bool                ffa_role_dirty;
    unsigned            user_players_at;

    /* cached snapshot + off-state proof counters */
    ping_adapt_snapshot_t snap;
    uint64_t            adapter_calls;
    uint64_t            queue_copies;
    uint64_t            status_probes;
    uint64_t            players_probes;
    uint64_t            roster_evaluations;
} pa_state_t;

static pa_state_t pa;

/* ======================================================================
 * small helpers
 * ====================================================================== */

static unsigned pa_now(void)
{
    /* The scheduler must use a genuine monotonic wall clock: com_localTime
     * and cls.realtime are advanced by a msec that `timescale` / `fixedtime`
     * can rewrite, which would make an injected delay lie. */
    return (unsigned)Sys_Milliseconds();
}

static void pa_debug(const char *fmt, ...) q_printf(1, 2);
static void pa_debug(const char *fmt, ...)
{
    va_list argptr;
    char text[MAX_STRING_CHARS];

    /* Event-based only — mode transitions, target changes, roster
     * invalidations, fail-open and generation resets.  Never per packet. */
    if (!cl_ping_adapt_debug || !cl_ping_adapt_debug->integer)
        return;

    va_start(argptr, fmt);
    Q_vsnprintf(text, sizeof(text), fmt, argptr);
    va_end(argptr);

    Com_Printf("[ping_adapt] %s\n", text);
}

static bool pa_session_live(void)
{
    return cls.state == ca_active
        && !cls.demo.playback
        && cls.netchan.protocol != 0;
}

static int pa_interval_ms(void)
{
    int v = cl_ping_adapt_check_interval_ms
          ? cl_ping_adapt_check_interval_ms->integer : 1000;
    return pa_clamp_int(v, 250, 10000);
}

static void pa_read_config(void)
{
    pa.cfg.mode        = (pa_mode_t)(cl_ping_adapt_mode ? cl_ping_adapt_mode->integer : 0);
    pa.cfg.source      = (pa_auto_source_t)(cl_ping_adapt_auto_source
                                            ? cl_ping_adapt_auto_source->integer : 0);
    pa.cfg.manual_ms   = cl_ping_adapt_manual_ms ? cl_ping_adapt_manual_ms->integer : 30;
    pa.cfg.range_min_ms = cl_ping_adapt_range_min_ms ? cl_ping_adapt_range_min_ms->integer : 20;
    pa.cfg.range_max_ms = cl_ping_adapt_range_max_ms ? cl_ping_adapt_range_max_ms->integer : 30;
    pa.cfg.offset_ms   = cl_ping_adapt_offset_ms ? cl_ping_adapt_offset_ms->integer : 0;
    pa.cfg.min_difference_ms = cl_ping_adapt_min_difference_ms
                             ? cl_ping_adapt_min_difference_ms->integer : 15;
    pa.cfg.max_ms      = cl_ping_adapt_max_ms ? cl_ping_adapt_max_ms->integer : 200;

    /* One owner clamps; callers never re-clamp independently. */
    pa_config_normalize(&pa.cfg);
}

/* ======================================================================
 * transport: netchan datagram adapter
 * ====================================================================== */

static void pa_emit(const pa_qentry_t *e, const void *data, void *user)
{
    (void)user;
    /* An actual socket failure stays the engine's existing visible network
     * result; this subsystem never relabels it as an intentional drop.
     *
     * Q2PRO-X 1.5 Network God: the physical send and the wire timestamp now
     * have ONE owner.  This function's contract is unchanged — first
     * emission of a sequence, duplicates and fragments excluded — the stamp
     * simply happens inside the single emitter instead of here. */
    CL_NetworkGod_WireSend(NS_CLIENT, data, e->len,
                           &cls.netchan.remote_address,
                           e->seq, e->dup_index, e->fragment);
}

static void pa_direct_datagram(const netchan_datagram_t *dg)
{
    CL_NetworkGod_WireSend(dg->sock, dg->data, dg->len, dg->address,
                           dg->outgoing_sequence, dg->dup_index, dg->fragment);
}

static void pa_send_adapter(const netchan_datagram_t *dg, void *user)
{
    unsigned delay;

    (void)user;
    pa.adapter_calls++;

    /* A capacity fault is a latched DIRECT mode, not merely one direct
     * packet.  Stay out of the queue until the controller's next bounded
     * evaluation explicitly rearms it. */
    if (pa.fail_open) {
        pa_direct_datagram(dg);
        return;
    }

    delay = (pa.result.delay_ms > 0) ? (unsigned)pa.result.delay_ms : 0;

    if (pa_queue_enqueue(&pa.queue, pa_now(), delay,
                         dg->outgoing_sequence, dg->dup_index, dg->dup_count,
                         dg->fragment, pa.generation, dg->data,
                         (unsigned)dg->len)) {
        pa.queue_copies++;
        return;
    }

    /* Capacity fault.  Nothing may be dropped, so the entire backlog is
     * emitted in order first and this datagram follows it directly — order
     * is preserved and the counter that must stay zero stays zero. */
    pa_queue_flush_all(&pa.queue, pa_emit, NULL);
    pa.queue.fail_open_count++;
    if (!pa.fail_open) {
        pa.fail_open = true;
        pa_debug("capacity fault: fail-open direct send until rearmed");
    }
    pa.result = (pa_result_t){ PA_STATUS_FAIL_OPEN, -1, 0, false };
    pa_direct_datagram(dg);
}

/* Transport-stage shim: the arbiter hands over the same immutable metadata
 * the netchan adapter used to receive, so the accepted body below is reached
 * unchanged. */
static void pa_transport_stage(const netchan_datagram_t *dg)
{
    pa_send_adapter(dg, NULL);
}

/* corrective C6 (TZ 5.4): while the Lab owns the delay stage, Ping
 * Adaptation must not attach a second queue behind it.  The latch is set by
 * an ATOMIC ownership transition: drain the accepted backlog in order,
 * detach, then let the Lab arm.  Resume re-enables ordinary attachment only
 * for the SAME still-valid generation. */
static bool pa_suspended_for_lab;
static void pa_detach(bool flush);

void CL_PingAdapt_SuspendForLab(void)
{
    if (!pa.initialized)
        return;
    pa_suspended_for_lab = true;
    if (pa.attached)
        pa_detach(true);        /* drains the backlog in FIFO order first */
    pa_debug("suspended for the Network Lab");
}

void CL_PingAdapt_ResumeAfterLab(unsigned expected_generation)
{
    if (!pa.initialized)
        return;
    pa_suspended_for_lab = false;
    if (expected_generation != pa.generation)
        pa_debug("lab resume ignored a stale generation (%u != %u)",
                 expected_generation, pa.generation);
    /* Re-attachment happens on the normal frame path once permitted. */
}

static void pa_attach(void)
{
    if (pa.attached)
        return;
    if (pa_suspended_for_lab)
        return;                 /* the Lab owns the single delay stage */

    if (!pa.entries)
        pa.entries = Z_TagMalloc(sizeof(pa_qentry_t) * PA_QUEUE_MAX_DATAGRAMS,
                                 TAG_GENERAL);
    if (!pa.bytes)
        pa.bytes = Z_TagMalloc(PA_QUEUE_MAX_BYTES, TAG_GENERAL);

    /* Point the queue at its storage and clear only the live ordering
     * state; lifetime diagnostics deliberately survive attach/detach. */
    pa.queue.entries = pa.entries;
    pa.queue.bytes   = pa.bytes;
    pa_queue_clear(&pa.queue);

    /* ONE netchan adapter owner: Ping adaptation claims a transport STAGE on
     * the Network God arbiter instead of installing a second adapter.  The
     * decision logic and the queue below are untouched. */
    CL_NetworkGod_TransportRequest(NG_STAGE_PING_ADAPT, pa_transport_stage);
    pa.attached = true;
    pa_debug("adapter installed (generation %u)", pa.generation);
}

static void pa_detach(bool flush)
{
    if (pa.attached) {
        /* Drain in FIFO order BEFORE the direct sender is restored, so a new
         * direct send can never overtake the backlog.  Flushing into a dead
         * netchan would send to a zeroed address, so it is skipped there —
         * that path always comes with a generation change, which discards
         * the previous endpoint's packets by contract. */
        if (flush && cls.netchan.protocol)
            pa_queue_flush_all(&pa.queue, pa_emit, NULL);
        CL_NetworkGod_TransportRequest(NG_STAGE_PING_ADAPT, NULL);
        pa.attached = false;
        pa_debug("adapter removed");
    }

    /* Off means no queue at all — the storage goes back too.  Lifetime
     * diagnostics survive, so ping_adapt_info stays meaningful across
     * toggles; only the live ordering state is cleared. */
    if (pa.entries) { Z_Free(pa.entries); pa.entries = NULL; }
    if (pa.bytes)   { Z_Free(pa.bytes);   pa.bytes = NULL; }
    pa.queue.entries = NULL;
    pa.queue.bytes   = NULL;
    pa_queue_clear(&pa.queue);
}

void CL_PingAdapt_DrainAndDetach(void)
{
    if (!pa.initialized)
        return;
    pa_detach(true);
    pa.result = (pa_result_t){ PA_STATUS_OFF, -1, 0, false };
}

void CL_PingAdapt_OnNetchanSetup(void)
{
    if (!pa.initialized)
        return;

    /* A brand-new netchan is a brand-new connection generation.  Anything
     * still queued belongs to the previous endpoint and must never reach the
     * new one; the adapter is reinstalled by the next frame if wanted. */
    pa.generation++;
    pa_detach(false);
    pa_rtt_reset(&pa.rtt);
    pa_range_episode_reset(&pa.range, pa.generation * 2654435761u + 1u);
    pa.fail_open = false;
    pa.was_active = false;
    pa.last_eval_ms = 0;
    pa.result = (pa_result_t){ pa.cfg.mode == PA_MODE_OFF
                              ? PA_STATUS_OFF : PA_STATUS_WAITING,
                              -1, 0, false };
    CL_PingAdapt_Reset(PA_RESET_WORLD);
    pa_debug("new connection generation %u", pa.generation);
}

void CL_PingAdapt_Pump(void)
{
    if (!pa.attached)
        return;
    pa_queue_pump(&pa.queue, pa_now(), pa_emit, NULL);
}

unsigned CL_PingAdapt_ClampSleep(unsigned msec)
{
    unsigned due;

    /* corrective C6 (TZ 5.4): ONE delivery-deadline seam.  The earliest of
     * the Ping Adaptation and Network Lab deadlines clamps the client sleep,
     * so neither queue is ever quantized to the frame rate. */
    {
        unsigned lab_due = CL_NetworkGod_LabNextDueIn();
        if (lab_due < msec)
            msec = lab_due;
    }
    if (!pa.attached || !pa.queue.count)
        return msec;

    due = pa_queue_next_due_in(&pa.queue, pa_now());
    if (due == PA_NO_DEADLINE)
        return msec;
    return due < msec ? due : msec;
}

/* ======================================================================
 * raw RTT observation
 * ====================================================================== */

void CL_PingAdapt_OnAcknowledge(unsigned sequence, unsigned now_realtime)
{
    client_history_t *h;
    int sample;

    if (!pa.initialized || pa.cfg.mode == PA_MODE_OFF)
        return;

    h = &cl.history[sequence & CMD_MASK];
    if (!h->cmdNumber || h->sequence != sequence)
        return;

    /* The two-clock contract lives in exactly one function, shared with the
     * test binary: only a sequence that really reached the wire produces a
     * controller sample, and the artificial delay can never enter it. */
    if (!pa_rtt_sample_real(h->wire_valid, h->wire_sent, now_realtime, &sample))
        return;

    /* One outgoing sequence contributes at most one RTT sample.  Server
     * frames may acknowledge the same sequence repeatedly; leaving the flag
     * valid would count those repeats as fresh, progressively larger RTTs. */
    h->wire_valid = false;
    pa_rtt_add(&pa.rtt, sample);
}

/* ======================================================================
 * peer ping bookkeeping
 * ====================================================================== */

static void pa_peer_add_ping(pa_peer_t *p, int ping, unsigned now_realtime)
{
    if (ping < 0 || ping > 9999)
        return;
    p->pings[p->ping_head] = ping;
    p->ping_head = (p->ping_head + 1) % PA_PEER_PING_WINDOW;
    if (p->ping_count < PA_PEER_PING_WINDOW)
        p->ping_count++;
    p->ping_time = now_realtime;
}

static int pa_peer_ping(const pa_peer_t *p)
{
    int tmp[PA_PEER_PING_WINDOW];
    int i, n = p->ping_count;

    if (n <= 0)
        return -1;
    for (i = 0; i < n; i++)
        tmp[i] = p->pings[i];
    /* pa_median_int caps at PA_RTT_WINDOW (7) >= PA_PEER_PING_WINDOW (5). */
    return pa_median_int(tmp, n);
}

static unsigned pa_peer_max_age(void)
{
    unsigned iv = (unsigned)pa_interval_ms();
    unsigned three = iv * 3;
    return three > 5000 ? three : 5000;
}

void CL_PingAdapt_OnCurrentServerStatus(const netadr_t *from,
                                        const serverStatus_t *status,
                                        unsigned request_generation)
{
    int i, j;

    if (!pa.initialized || pa.cfg.mode == PA_MODE_OFF)
        return;
    if (!from || !status)
        return;
    if (!pa_session_live())
        return;
    /* Scope every reply to the exact current server endpoint. */
    if (!NET_IsEqualAdr(from, &cls.serverAddress))
        return;
    if (request_generation != pa.generation)
        return;

    pa.status_pending = false;
    pa.status_stamp = cls.realtime;

    /* status carries {score, ping, name} only — never a slot, team or
     * spectator field — so it can refresh pings but can never classify a
     * role.  Correlate by exact name first; a case-insensitive match is
     * accepted only when it is unique. */
    for (i = 0; i < status->numPlayers; i++) {
        const char *sname = status->players[i].name;
        int exact = -1, ci_hit = -1, ci_count = 0;

        if (!sname[0])
            continue;

        for (j = 0; j < MAX_CLIENTS; j++) {
            if (!pa.peers[j].present || !pa.peers[j].name[0])
                continue;
            if (!strcmp(pa.peers[j].name, sname)) {
                if (exact >= 0) { exact = -2; break; }   /* ambiguous */
                exact = j;
            } else if (!Q_stricmp(pa.peers[j].name, sname)) {
                ci_hit = j;
                ci_count++;
            }
        }

        if (exact >= 0)
            pa_peer_add_ping(&pa.peers[exact], status->players[i].ping, cls.realtime);
        else if (exact == -1 && ci_count == 1)
            pa_peer_add_ping(&pa.peers[ci_hit], status->players[i].ping, cls.realtime);
        /* otherwise: ambiguous — leave this peer stale, which fails closed */
    }
}

static void pa_request_status(unsigned now)
{
    unsigned gap = (unsigned)pa_interval_ms();

    if (gap < 1000)
        gap = 1000;

    /* Coalesce: never duplicate a probe while one is fresh/pending, and let
     * a faster target tick simply reuse the newest sample. */
    if (pa.status_probe_at && now - pa.status_probe_at < gap)
        return;
    /* Reuse any fresh current-server status request, regardless of whether
     * UI, timers, mirror policy or Ping adaptation created it. */
    if (CL_HasRecentServerStatusRequest(&cls.serverAddress, gap,
                                        pa.generation))
        return;

    pa.status_probe_at = now ? now : 1;
    pa.status_pending = true;
    pa.status_probes++;
    CL_PingAdaptSendStatus(&cls.serverAddress);
}

/* ======================================================================
 * OpenTDM roster adapter
 *
 * The magic configstring / stat indices have exactly one owner in this
 * client — opentdm_team_hud.c — and this adapter reuses that owner's
 * exported helpers instead of keeping a second copy that could drift.
 * ====================================================================== */

static void pa_roster_clear_peers(void)
{
    int i;
    for (i = 0; i < MAX_CLIENTS; i++) {
        pa.peers[i].present  = false;
        pa.peers[i].active   = false;
        pa.peers[i].opposing = false;
    }
}

static void pa_roster_forget_peer(int slot)
{
    if (slot < 0 || slot >= MAX_CLIENTS)
        return;
    memset(&pa.peers[slot], 0, sizeof(pa.peers[slot]));
}

static void pa_peer_set_name(pa_peer_t *p, const char *name)
{
    if (!p || !name)
        return;

    if (strcmp(p->name, name)) {
        /* A slot is not an identity.  When another player occupies it, none
         * of the previous player's median samples may survive. */
        memset(p->pings, 0, sizeof(p->pings));
        p->ping_count = 0;
        p->ping_head = 0;
        p->ping_time = 0;
        Q_strlcpy(p->name, name, sizeof(p->name));
    }
}

static bool pa_slot_name(int slot, char *out, size_t out_size)
{
    const char *n;

    if (slot < 0 || slot >= MAX_CLIENTS)
        return false;
    n = cl.clientinfo[slot].name;
    if (!n || !n[0])
        return false;
    Q_strlcpy(out, n, out_size);
    return true;
}

static bool pa_build_opentdm_cohort(void)
{
    char team[32];
    char name[MAX_CLIENT_NAME];
    int me, i;
    int n = 0;

    me = OTH_LocalSlot();
    if (me < 0 || me >= cl.maxclients)
        return false;

    /* A spectating / chasing local player has no opponents by definition. */
    if (OTH_LocalIsSpectatorContext())
        return false;

    if (!OTH_GetTeamLabelForSlot(me, pa.local_team, sizeof(pa.local_team)))
        return false;
    pa.local_slot = me;
    pa.local_active = true;

    for (i = 0; i < cl.maxclients && i < MAX_CLIENTS; i++) {
        if (i == me)
            continue;
        if (!OTH_GetTeamLabelForSlot(i, team, sizeof(team))) {
            /* No parsed label = spectator or unknown. Either way, excluded. */
            pa.peers[i].present = pa.peers[i].active = pa.peers[i].opposing = false;
            continue;
        }
        if (!Q_stricmp(team, pa.local_team)) {
            pa.peers[i].present = true;
            pa.peers[i].active  = true;
            pa.peers[i].opposing = false;
            Q_strlcpy(pa.peers[i].team, team, sizeof(pa.peers[i].team));
            if (pa_slot_name(i, name, sizeof(name)))
                pa_peer_set_name(&pa.peers[i], name);
            continue;
        }

        if (!pa_slot_name(i, name, sizeof(name))) {
            /* An opposing slot we cannot name cannot be correlated with a
             * status ping, so the cohort is incomplete. */
            return false;
        }
        pa_peer_set_name(&pa.peers[i], name);
        Q_strlcpy(pa.peers[i].team, team, sizeof(pa.peers[i].team));
        pa.peers[i].present  = true;
        pa.peers[i].active   = true;
        pa.peers[i].opposing = true;
        n++;
    }

    /* Duel is naturally the one-opponent instance of the opposing-team mean;
     * no scoreboard-title or hostname detection is needed. */
    return n > 0;
}

/* ======================================================================
 * OpenFFA roster adapter
 * ====================================================================== */

static bool pa_is_openffa_candidate(void)
{
    return cl.gamedir[0] && !Q_stricmp(cl.gamedir, "openffa");
}

static void pa_ffa_invalidate(const char *why)
{
    if (pa.ffa_confirmed || pa.ffa_rows)
        pa_debug("openffa roster invalidated: %s", why);
    pa.ffa_confirmed = false;
    pa.ffa_collecting = false;
    pa.ffa_probe_pending = false;
    pa.ffa_rows = 0;
    memset(pa.ffa_seen, 0, sizeof(pa.ffa_seen));
    memset(pa.ffa_spect, 0, sizeof(pa.ffa_spect));
}

static void pa_ffa_probe(unsigned now)
{
    if (pa.ffa_probe_pending)
        return;
    if (pa.ffa_probe_at && now - pa.ffa_probe_at < PA_FFA_PROBE_MIN_GAP_MS)
        return;
    /* Do not swallow the user's own `players` output; wait it out instead. */
    if (pa.user_players_at && now - pa.user_players_at < PA_USER_PLAYERS_GUARD_MS)
        return;

    pa.ffa_probe_at = now ? now : 1;
    pa.ffa_probe_pending = true;
    pa.ffa_collecting = false;
    pa.ffa_ambiguous = false;
    pa.ffa_has_address = false;
    pa.ffa_rows = 0;
    memset(pa.ffa_seen, 0, sizeof(pa.ffa_seen));
    memset(pa.ffa_spect, 0, sizeof(pa.ffa_spect));
    pa.players_probes++;
    CL_ClientCommand("players");
    pa_debug("openffa roster probe sent");
}

static void pa_ffa_finish(unsigned now)
{
    int i;

    pa.ffa_probe_pending = false;
    pa.ffa_collecting = false;

    if (pa.ffa_ambiguous || !pa.ffa_rows) {
        pa_ffa_invalidate(pa.ffa_ambiguous ? "ambiguous reply" : "empty reply");
        return;
    }

    pa.ffa_confirmed = true;
    pa.ffa_roster_at = now;
    pa.ffa_role_dirty = false;

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!pa.ffa_seen[i]) {
            /* Not listed = not connected/spawned; drop any stale record. */
            if (pa.peers[i].present)
                pa_roster_forget_peer(i);
        }
    }
}

static bool pa_ffa_identity_changed(void)
{
    int i;
    char name[MAX_CLIENT_NAME];

    if (!pa.ffa_confirmed)
        return false;

    for (i = 0; i < MAX_CLIENTS; i++) {
        bool have_name;

        if (!pa.ffa_seen[i])
            continue;
        have_name = pa_slot_name(i, name, sizeof(name));
        if (!have_name || strcmp(name, pa.peers[i].name))
            return true;
    }
    return false;
}

/* Consume exactly one line of a pending internal `players` reply.
 * Returns true only for an exactly matched line, which is then hidden. */
static bool pa_ffa_consume_line(const char *line)
{
    pa_ffa_row_t row;
    pa_ffa_line_t kind;

    if (!pa.ffa_probe_pending)
        return false;

    kind = pa_ffa_classify_line(line, &pa.ffa_has_address, &row);

    if (kind == PA_FFA_LINE_HEADER) {
        if (pa.ffa_collecting) {
            /* Two replies in flight: cannot be disambiguated, so nothing
             * more is hidden and the roster is re-probed later. */
            pa.ffa_ambiguous = true;
            pa.ffa_collecting = false;
            pa.ffa_probe_pending = false;
            return false;
        }
        pa.ffa_collecting = true;
        return true;
    }

    if (!pa.ffa_collecting)
        return false;

    if (kind == PA_FFA_LINE_SEPARATOR)
        return true;

    if (kind == PA_FFA_LINE_ROW) {
        if (pa.ffa_rows >= PA_FFA_MAX_ROWS || row.slot >= MAX_CLIENTS) {
            pa.ffa_ambiguous = true;
            return false;
        }
        if (pa.ffa_seen[row.slot]) {
            pa.ffa_ambiguous = true;
            return false;
        }
        pa.ffa_seen[row.slot]  = true;
        pa.ffa_spect[row.slot] = row.spectator;
        pa.peers[row.slot].present = true;
        pa.peers[row.slot].active  = !row.spectator;
        pa_peer_set_name(&pa.peers[row.slot], row.name);
        pa_peer_add_ping(&pa.peers[row.slot], row.ping, cls.realtime);
        pa.ffa_rows++;
        return true;
    }

    /* Anything else terminates the reply and stays visible. */
    pa_ffa_finish(pa_now());
    return false;
}

static bool pa_build_openffa_cohort(void)
{
    int me, i, n = 0;

    if (!pa.ffa_confirmed)
        return false;

    me = cl.frame.clientNum;
    if (me < 0 || me >= MAX_CLIENTS)
        return false;
    pa.local_slot = me;
    pa.local_active = pa.ffa_seen[me] && !pa.ffa_spect[me];
    pa.local_team[0] = '\0';

    /* A local spectator has no opponents to follow. */
    if (!pa.local_active)
        return false;

    for (i = 0; i < MAX_CLIENTS; i++) {
        pa.peers[i].opposing = false;
        if (i == me || !pa.ffa_seen[i])
            continue;
        /* Role comes from the exact `players` grammar, never from a
         * score-of-zero heuristic — OpenFFA prints `0` for an active player
         * with no frags and the literal `SPECT` for a spectator. */
        if (pa.ffa_spect[i])
            continue;
        if (!pa.peers[i].name[0])
            return false;
        pa.peers[i].opposing = true;
        n++;
    }

    return n > 0;
}

/* ======================================================================
 * roster evaluation
 * ====================================================================== */

static void pa_evaluate_roster(unsigned now)
{
    int i;
    static pa_cohort_peer_t view[MAX_CLIENTS];
    unsigned max_age = pa_peer_max_age();
    bool ok;

    pa.roster_evaluations++;
    pa.cohort_ready = false;
    pa.peer_count = 0;
    pa.peer_mean_ms = 0;
    pa.local_active = false;
    pa.local_slot = -1;
    pa.local_team[0] = '\0';

    if (!pa_session_live()) {
        pa.roster = PA_ROSTER_NONE;
        pa.roster_supported = false;
        return;
    }

    if (OTH_IsOpenTDMRuntime()) {
        if (pa.roster != PA_ROSTER_OPENTDM) {
            pa_roster_clear_peers();
            pa_debug("roster adapter: OpenTDM");
        }
        pa.roster = PA_ROSTER_OPENTDM;
        pa.roster_supported = true;
        ok = pa_build_opentdm_cohort();
    } else if (pa_is_openffa_candidate()) {
        if (pa.roster != PA_ROSTER_OPENFFA) {
            pa_roster_clear_peers();
            pa_ffa_invalidate("adapter switch");
            pa_debug("roster adapter: OpenFFA");
        }
        pa.roster = PA_ROSTER_OPENFFA;
        pa.roster_supported = true;

        /* Refresh only on a role change or the 30 s safety interval —
         * never every frame and never every 1 s ping evaluation. */
        if (pa_ffa_identity_changed())
            pa.ffa_role_dirty = true;

        if (!pa.ffa_confirmed || pa.ffa_role_dirty ||
            (pa.ffa_roster_at && now - pa.ffa_roster_at > PA_FFA_PROBE_SAFETY_MS))
            pa_ffa_probe(now);

        if (pa.ffa_probe_pending && now - pa.ffa_probe_at > PA_FFA_PROBE_WINDOW_MS)
            pa_ffa_finish(now);

        ok = pa_build_openffa_cohort();
    } else {
        /* An unknown or forked mod does not inherit another mod's
         * heuristics; Players simply reports an unsupported roster. */
        if (pa.roster != PA_ROSTER_NONE)
            pa_roster_clear_peers();
        pa.roster = PA_ROSTER_NONE;
        pa.roster_supported = false;
        return;
    }

    pa.roster_stamp = cls.realtime;

    if (!ok)
        return;

    /* Hand the roster adapters' result to the one owner of the fail-closed
     * rule.  Freshness, completeness, emptiness and the mean are decided
     * there, so this function only reports what the mod told us. */
    for (i = 0; i < MAX_CLIENTS; i++) {
        view[i].opposing = pa.peers[i].opposing;
        view[i].ping_ms  = pa.peers[i].opposing ? pa_peer_ping(&pa.peers[i]) : -1;
        view[i].age_ms   = pa.peers[i].ping_time
                         ? cls.realtime - pa.peers[i].ping_time : UINT_MAX;
    }

    pa.cohort_ready = pa_cohort_reference(view, MAX_CLIENTS, max_age,
                                          &pa.peer_mean_ms, &pa.peer_count);
}

/* ======================================================================
 * parser observation hooks
 * ====================================================================== */

bool CL_PingAdapt_OnServerPrint(int level, const char *text)
{
    const char *line;
    char buf[MAX_STRING_CHARS];
    char name[PA_NAME_SIZE];
    bool entered;
    size_t n;
    bool consumed_any = false;

    (void)level;

    if (!pa.initialized || pa.cfg.mode == PA_MODE_OFF)
        return false;
    if (pa.roster != PA_ROSTER_OPENFFA || !text || !text[0])
        return false;

    /* One print payload can carry several lines: the OpenFFA header is a
     * single cprintf containing two of them.
     *
     * The payload is hidden only when EVERY line in it matched the exact
     * grammar.  Hiding part of a print would corrupt the console output of
     * whatever else was in it, so a mixed payload stays fully visible even
     * though the roster state it carried has already been absorbed. */
    line = text;
    while (*line) {
        const char *end = strchr(line, '\n');
        n = end ? (size_t)(end - line) : strlen(line);
        if (n >= sizeof(buf))
            return false;
        memcpy(buf, line, n);
        buf[n] = '\0';

        if (pa_ffa_parse_role_broadcast(buf, name, sizeof(name), &entered)) {
            /* Passive, always-visible transitions: they invalidate roles but
             * are never hidden from the user. */
            pa.ffa_role_dirty = true;
            pa_debug("openffa role change (%s %s)", name,
                     entered ? "entered" : "sidelines");
            return false;
        }

        if (!buf[0]) {
            /* A trailing empty segment after the final newline is part of
             * an otherwise fully matched payload. */
            line = end ? end + 1 : line + n;
            continue;
        }

        if (!pa_ffa_consume_line(buf))
            return false;
        consumed_any = true;

        line = end ? end + 1 : line + n;
    }

    return consumed_any;
}

void CL_PingAdapt_OnServerLayout(const char *layout)
{
    if (!pa.initialized || pa.cfg.mode == PA_MODE_OFF)
        return;
    if (pa.roster != PA_ROSTER_OPENFFA || !layout)
        return;

    /* A naturally received OpenFFA scoreboard distinguishes rank rows from
     * `(observing)` spectator rows, but carries no slot numbers, so it can
     * only hint that roles moved.  The authoritative refresh is the bounded
     * `players` probe. */
    if (strstr(layout, "(observing)") || strstr(layout, "(-> "))
        pa.ffa_role_dirty = true;
}

void CL_PingAdapt_OnUserForward(const char *command)
{
    if (!pa.initialized || !command)
        return;
    if (!Q_stricmp(command, "players") || !Q_stricmp(command, "playerlist")) {
        pa.user_players_at = pa_now();
        /* If our own probe was in flight, stop hiding anything at all. */
        if (pa.ffa_probe_pending) {
            pa.ffa_ambiguous = true;
            pa.ffa_probe_pending = false;
            pa.ffa_collecting = false;
        }
    }
}

unsigned CL_PingAdapt_RequestGeneration(void)
{
    return pa.initialized ? pa.generation : 0;
}

/* ======================================================================
 * snapshot
 * ====================================================================== */

static void pa_publish_snapshot(void)
{
    ping_adapt_snapshot_t *s = &pa.snap;
    unsigned now = pa_now();

    memset(s, 0, sizeof(*s));
    s->requested_mode = pa.cfg.mode;
    s->source         = pa.cfg.source;
    s->status         = pa.result.status;
    s->compact_label  = pa_compact_mode_label(&pa.cfg, pa.result.status);

    s->real_ready   = pa_rtt_ready(&pa.rtt);
    s->real_rtt_ms  = pa_rtt_value(&pa.rtt);
    s->real_samples = pa.rtt.filled;
    s->effective_rtt_ms = (cls.netchan.protocol && cls.state == ca_active)
                        ? cls.measure.ping : -1;
    s->target_ms = pa.result.target_ms;
    s->delay_ms  = pa.result.delay_ms;
    s->capped    = pa.result.capped;

    s->cfg_manual_ms         = pa.cfg.manual_ms;
    s->cfg_range_min_ms      = pa.cfg.range_min_ms;
    s->cfg_range_max_ms      = pa.cfg.range_max_ms;
    s->cfg_offset_ms         = pa.cfg.offset_ms;
    s->cfg_min_difference_ms = pa.cfg.min_difference_ms;
    s->cfg_max_ms            = pa.cfg.max_ms;
    s->cfg_interval_ms       = pa_interval_ms();

    s->roster           = pa.roster;
    s->roster_supported = pa.roster_supported;
    s->local_active     = pa.local_active;
    s->local_slot       = pa.local_slot;
    Q_strlcpy(s->local_team, pa.local_team, sizeof(s->local_team));
    s->cohort_ready = pa.cohort_ready;
    s->peer_count   = pa.peer_count;
    s->peer_mean_ms = pa.peer_mean_ms;
    s->status_age_ms = pa.status_stamp ? cls.realtime - pa.status_stamp : 0;
    s->roster_age_ms = pa.roster_stamp ? cls.realtime - pa.roster_stamp : 0;

    /* Countdown to the next evaluation, so the HUD can show WHEN the target
     * may change rather than only what it is right now. */
    {
        unsigned iv = (unsigned)pa_interval_ms();
        unsigned elapsed = now - pa.last_eval_ms;
        s->next_eval_ms = (!pa.last_eval_ms || elapsed >= iv) ? 0 : iv - elapsed;
    }

    s->attached          = pa.attached;
    s->queue_count       = pa.queue.count;
    s->queue_bytes       = pa_queue_bytes(&pa.queue);
    s->queue_oldest_ms   = pa_queue_oldest_age(&pa.queue, now);
    s->queue_next_due_ms = pa_queue_next_due_in(&pa.queue, now);
    s->total_enqueued    = pa.queue.total_enqueued;
    s->total_released    = pa.queue.total_released;
    s->fail_open_count   = pa.queue.fail_open_count;
    s->introduced_drops  = pa.queue.introduced_drops;
    s->introduced_reorders = pa.queue.introduced_reorders;

    s->generation        = pa.generation;
    s->autoport_scanning = NetAutoPort_IsMode2Scanning();

    s->adapter_calls      = pa.adapter_calls;
    s->queue_copies       = pa.queue_copies;
    s->status_probes      = pa.status_probes;
    s->players_probes     = pa.players_probes;
    s->roster_evaluations = pa.roster_evaluations;
}

bool CL_PingAdapt_GetSnapshot(ping_adapt_snapshot_t *out)
{
    if (!out || !pa.initialized)
        return false;

    *out = pa.snap;

    /* While the subsystem is off it deliberately publishes nothing per frame,
     * so the few fields that are free to read are refreshed here instead.
     * That keeps `ping_adapt_info` truthful in mode 0 without giving the off
     * state any per-frame work: this runs only when someone actually asks. */
    out->requested_mode = pa.cfg.mode;
    out->source         = pa.cfg.source;
    out->compact_label  = pa_compact_mode_label(&pa.cfg, out->status);
    out->effective_rtt_ms = (cls.netchan.protocol && cls.state == ca_active)
                          ? cls.measure.ping : -1;
    out->cfg_manual_ms         = pa.cfg.manual_ms;
    out->cfg_range_min_ms      = pa.cfg.range_min_ms;
    out->cfg_range_max_ms      = pa.cfg.range_max_ms;
    out->cfg_offset_ms         = pa.cfg.offset_ms;
    out->cfg_min_difference_ms = pa.cfg.min_difference_ms;
    out->cfg_max_ms            = pa.cfg.max_ms;
    out->cfg_interval_ms       = pa_interval_ms();
    return true;
}

/* ======================================================================
 * frame
 * ====================================================================== */

void CL_PingAdapt_Frame(unsigned now_ms)
{
    pa_mode_t prev_mode = pa.cfg.mode;
    pa_mode_t requested_mode;
    pa_status_t prev_status;
    int prev_delay;
    pa_inputs_t in;

    if (!pa.initialized)
        return;

    prev_status = pa.result.status;
    prev_delay  = pa.result.delay_ms;

    /* The disabled fast path reads only its one master.  Reading and
     * normalising every unrelated setting each frame would contradict the
     * documented mode-0 contract even if it happened to be cheap. */
    requested_mode = (pa_mode_t)(cl_ping_adapt_mode
                                 ? cl_ping_adapt_mode->integer : 0);
    if (requested_mode < PA_MODE_OFF || requested_mode > PA_MODE_AUTO)
        requested_mode = PA_MODE_OFF;

    /* ---- OFF: the genuine fast path ------------------------------------
     * Nothing beyond reading the mode cvar runs.  The only exception is a
     * one-time ordered drain when the user has just switched off. */
    if (requested_mode == PA_MODE_OFF) {
        pa.cfg.mode = PA_MODE_OFF;
        if (prev_mode != PA_MODE_OFF) {
            pa.adapter_calls = pa.queue_copies = 0;
            pa.status_probes = pa.players_probes = pa.roster_evaluations = 0;
        }
        if (pa.attached || pa.queue.count || pa.entries) {
            pa_detach(true);
            pa.result = (pa_result_t){ PA_STATUS_OFF, -1, 0, false };
            pa_rtt_reset(&pa.rtt);
            pa_publish_snapshot();
            pa_debug("mode off: drained and detached");
        } else if (prev_mode != PA_MODE_OFF) {
            pa.result = (pa_result_t){ PA_STATUS_OFF, -1, 0, false };
            pa_publish_snapshot();
        }
        return;
    }

    pa_read_config();

    /* Demo playback and any non-active state never receive artificial
     * gameplay delay. */
    if (!pa_session_live()) {
        if (pa.attached)
            pa_detach(true);
        pa.result = (pa_result_t){ PA_STATUS_WAITING, -1, 0, false };
        pa_publish_snapshot();
        return;
    }

    /* The live autoport scan must see the real path: drain, bypass, and
     * require fresh raw samples before rearming afterwards. */
    if (NetAutoPort_IsMode2Scanning()) {
        if (pa.attached) {
            pa_detach(true);
            pa_rtt_reset(&pa.rtt);
            pa_debug("suspended by autoport scan");
        }
        pa.result = (pa_result_t){ PA_STATUS_SUSPENDED, -1, 0, false };
        pa_publish_snapshot();
        return;
    }

    /* The adapter must be installed before any evaluation so raw RTT samples
     * can start accumulating: it is what stamps the wire timestamps.  While
     * the computed delay is zero it simply releases every datagram on the
     * same pump that enqueued it. */
    if (!pa.attached)
        pa_attach();

    if (now_ms - pa.last_eval_ms >= (unsigned)pa_interval_ms() || !pa.last_eval_ms) {
        pa.last_eval_ms = now_ms ? now_ms : 1;

        if (pa.cfg.mode == PA_MODE_AUTO && pa.cfg.source == PA_SRC_PLAYERS) {
            pa_evaluate_roster(now_ms);
            /* Only probe when an exact roster adapter actually owns this mod.
             * On an unsupported or forked mod the answer is already `bypass`,
             * so asking the server for pings would be traffic with no sink. */
            if (pa.roster_supported)
                pa_request_status(now_ms);
        } else {
            /* Range and Manual are mod-independent: no roster work, no
             * status probe, no OpenFFA command traffic at all. */
            pa.roster_supported = false;
            pa.cohort_ready = false;
            pa.peer_count = 0;
        }

        /* Rearm from a capacity fault only once the backlog is gone. */
        if (pa.fail_open && pa.queue.count == 0) {
            pa.fail_open = false;
            pa_debug("rearmed after capacity fault");
        }

        in.real_ready       = pa_rtt_ready(&pa.rtt);
        in.real_rtt_ms      = pa_rtt_value(&pa.rtt);
        in.roster_supported = pa.roster_supported;
        in.cohort_ready     = pa.cohort_ready;
        in.peer_ping_ms     = pa.peer_mean_ms;
        in.suspended        = false;
        in.fail_open        = pa.fail_open;

        /* A bypass -> active transition starts a new Range episode; an
         * ordinary evaluation never rerolls the chosen target. */
        {
            bool active_now;
            pa_result_t r;

            if (!pa.was_active)
                pa_range_episode_reset(&pa.range,
                                       pa.generation * 2654435761u + now_ms + 1u);

            r = pa_compute(&pa.cfg, &in, &pa.range);
            active_now = (r.delay_ms > 0);
            pa.result = r;
            pa.was_active = active_now;
        }

        if (pa.result.status != prev_status || pa.result.delay_ms != prev_delay)
            pa_debug("mode=%s status=%s real=%d target=%d delay=%d",
                     pa_compact_mode_label(&pa.cfg, pa.result.status),
                     pa_status_name(pa.result.status),
                     in.real_ready ? in.real_rtt_ms : -1,
                     pa.result.target_ms, pa.result.delay_ms);
    }

    pa_publish_snapshot();
}

/* ======================================================================
 * reset / commands
 * ====================================================================== */

void CL_PingAdapt_Reset(ping_adapt_reset_reason_t reason)
{
    if (!pa.initialized)
        return;

    switch (reason) {
    case PA_RESET_NEW_NETCHAN:
        CL_PingAdapt_OnNetchanSetup();
        return;

    case PA_RESET_WORLD:
        /* A map change on the SAME netchan keeps the session, the queue and
         * the raw RTT filter; only the roster is world-scoped. */
        pa_roster_clear_peers();
        pa_ffa_invalidate("world change");
        pa.roster = PA_ROSTER_NONE;
        pa.roster_supported = false;
        pa.cohort_ready = false;
        pa.peer_count = 0;
        pa.peer_mean_ms = 0;
        pa.status_stamp = 0;
        pa.status_probe_at = 0;
        pa.status_pending = false;
        pa.ffa_roster_at = 0;
        pa.ffa_probe_at = 0;
        pa.roster_stamp = 0;
        return;

    case PA_RESET_USER:
        /* Preserve packet order: drain the current session in FIFO order
         * before the controller state is thrown away. */
        if (pa.attached)
            pa_queue_flush_all(&pa.queue, pa_emit, NULL);
        pa_queue_clear(&pa.queue);
        pa_rtt_reset(&pa.rtt);
        pa_range_episode_reset(&pa.range, pa.generation * 2654435761u + 7u);
        pa.fail_open = false;
        pa.was_active = false;
        pa.last_eval_ms = 0;
        CL_PingAdapt_Reset(PA_RESET_WORLD);
        pa.result = (pa_result_t){ PA_STATUS_WAITING, -1, 0, false };
        pa_publish_snapshot();
        return;
    }
}

static const char *pa_roster_name(pa_roster_kind_t k)
{
    switch (k) {
    case PA_ROSTER_OPENTDM: return "OpenTDM";
    case PA_ROSTER_OPENFFA: return "OpenFFA";
    default:                return "none";
    }
}

static const char *pa_mode_name(pa_mode_t m)
{
    switch (m) {
    case PA_MODE_MANUAL: return "manual";
    case PA_MODE_AUTO:   return "automatic";
    default:             return "off";
    }
}

static void CL_PingAdaptInfo_f(void)
{
    ping_adapt_snapshot_t s;
    int i, shown = 0;

    /* On-demand diagnostics may read all settings even while mode 0 keeps its
     * per-frame path to the single master read. */
    if (cl_ping_adapt_mode && cl_ping_adapt_mode->integer == PA_MODE_OFF)
        pa_read_config();

    if (!CL_PingAdapt_GetSnapshot(&s)) {
        Com_Printf("Ping adaptation is not initialized.\n");
        return;
    }

    Com_Printf("--- Ping adaptation ---\n");
    Com_Printf("requested mode  : %s%s%s\n", pa_mode_name(s.requested_mode),
               s.requested_mode == PA_MODE_AUTO ? " / " : "",
               s.requested_mode == PA_MODE_AUTO
                   ? (s.source == PA_SRC_PLAYERS ? "players" : "range") : "");
    Com_Printf("effective state : %s\n", pa_status_name(s.status));
    Com_Printf("compact label   : %s\n", s.compact_label ? s.compact_label : "?");

    if (s.real_ready)
        Com_Printf("real RTT        : %d ms (%d samples)\n",
                   s.real_rtt_ms, s.real_samples);
    else
        Com_Printf("real RTT        : not ready (%d/%d samples)\n",
                   s.real_samples, PA_RTT_MIN_SAMPLES);

    if (s.effective_rtt_ms >= 0)
        Com_Printf("effective RTT   : %d ms\n", s.effective_rtt_ms);
    else
        Com_Printf("effective RTT   : --\n");

    if (s.target_ms >= 0)
        Com_Printf("target / delay  : %d ms / %d ms%s\n",
                   s.target_ms, s.delay_ms, s.capped ? "  (capped)" : "");
    else
        Com_Printf("target / delay  : -- / %d ms\n", s.delay_ms);

    Com_Printf("effective cfg   : manual=%d range=%d..%d offset=%+d mindiff=%d max=%d interval=%d\n",
               s.cfg_manual_ms, s.cfg_range_min_ms, s.cfg_range_max_ms,
               s.cfg_offset_ms, s.cfg_min_difference_ms, s.cfg_max_ms,
               s.cfg_interval_ms);

    Com_Printf("roster adapter  : %s (%s)\n", pa_roster_name(s.roster),
               s.roster_supported ? "supported" : "unsupported");
    Com_Printf("local           : slot=%d role=%s%s%s\n", s.local_slot,
               s.local_active ? "active" : "spectator/unknown",
               s.local_team[0] ? " team=" : "", s.local_team);
    Com_Printf("cohort          : %s, %d peer(s), mean %d ms\n",
               s.cohort_ready ? "ready" : "not ready",
               s.peer_count, s.peer_mean_ms);

    for (i = 0; i < MAX_CLIENTS && shown < 16; i++) {
        if (!pa.peers[i].opposing)
            continue;
        Com_Printf("  peer %2d       : %-16s ping %d ms (age %u ms)\n", i,
                   pa.peers[i].name, pa_peer_ping(&pa.peers[i]),
                   cls.realtime - pa.peers[i].ping_time);
        shown++;
    }

    Com_Printf("status age      : %u ms   roster age: %u ms\n",
               s.status_age_ms, s.roster_age_ms);
    Com_Printf("queue           : %s, %u datagram(s), %u byte(s), oldest %u ms\n",
               s.attached ? "attached" : "detached",
               s.queue_count, s.queue_bytes, s.queue_oldest_ms);
    if (s.queue_next_due_ms == PA_NO_DEADLINE)
        Com_Printf("next due        : --\n");
    else
        Com_Printf("next due        : %u ms\n", s.queue_next_due_ms);
    Com_Printf("totals          : enqueued %llu, released %llu, fail-open %u\n",
               (unsigned long long)s.total_enqueued,
               (unsigned long long)s.total_released, s.fail_open_count);
    Com_Printf("introduced drops=%u reorders=%u\n",
               s.introduced_drops, s.introduced_reorders);
    Com_Printf("generation      : %u   autoport scan: %s\n",
               s.generation, s.autoport_scanning ? "yes" : "no");
    Com_Printf("off-state proof : adapter=%llu copies=%llu status=%llu players=%llu roster=%llu\n",
               (unsigned long long)s.adapter_calls,
               (unsigned long long)s.queue_copies,
               (unsigned long long)s.status_probes,
               (unsigned long long)s.players_probes,
               (unsigned long long)s.roster_evaluations);
}

static void CL_PingAdaptReset_f(void)
{
    CL_PingAdapt_Reset(PA_RESET_USER);
    Com_Printf("Ping adaptation controller reset (queued packets were sent in order).\n");
}

static const cmdreg_t pa_cmds[] = {
    { "ping_adapt_info",  CL_PingAdaptInfo_f  },
    { "ping_adapt_reset", CL_PingAdaptReset_f },
    { NULL }
};

void CL_PingAdapt_Init(void)
{
    if (pa.initialized)
        return;

    memset(&pa, 0, sizeof(pa));

    cl_ping_adapt_mode =
        Cvar_Get("cl_ping_adapt_mode", "0", PA_CVAR);
    cl_ping_adapt_manual_ms =
        Cvar_Get("cl_ping_adapt_manual_ms", "30", PA_CVAR);
    cl_ping_adapt_auto_source =
        Cvar_Get("cl_ping_adapt_auto_source", "0", PA_CVAR);
    cl_ping_adapt_range_min_ms =
        Cvar_Get("cl_ping_adapt_range_min_ms", "20", PA_CVAR);
    cl_ping_adapt_range_max_ms =
        Cvar_Get("cl_ping_adapt_range_max_ms", "30", PA_CVAR);
    cl_ping_adapt_check_interval_ms =
        Cvar_Get("cl_ping_adapt_check_interval_ms", "1000", PA_CVAR);
    cl_ping_adapt_offset_ms =
        Cvar_Get("cl_ping_adapt_offset_ms", "0", PA_CVAR);
    cl_ping_adapt_min_difference_ms =
        Cvar_Get("cl_ping_adapt_min_difference_ms", "15", PA_CVAR);
    cl_ping_adapt_max_ms =
        Cvar_Get("cl_ping_adapt_max_ms", "200", PA_CVAR);
    cl_ping_adapt_debug =
        Cvar_Get("cl_ping_adapt_debug", "0", PA_CVAR);

    Cmd_Register(pa_cmds);

    pa_queue_init(&pa.queue, NULL, NULL);
    pa_rtt_reset(&pa.rtt);
    pa_range_episode_reset(&pa.range, 0x2545F491u);
    pa.local_slot = -1;
    pa.result = (pa_result_t){ PA_STATUS_OFF, -1, 0, false };
    pa.initialized = true;
    pa_read_config();
    pa_publish_snapshot();
}

void CL_PingAdapt_Shutdown(void)
{
    if (!pa.initialized)
        return;
    pa_detach(false);
    Cmd_Deregister(pa_cmds);
    memset(&pa, 0, sizeof(pa));
}
