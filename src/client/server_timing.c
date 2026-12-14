/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * server_timing.c - engine glue of the Beta 12.1 snapshot clock owner.
 * Decisions are in server_timing_core.c; this file reads/writes engine state.
 *
 * Wire contract: O:\Claude2\q2pro\q2pro-60hz-client.md (DosZone exact-v1).
 *   C -> S  clc_setting CLS_EXACTFPS 1   (only with the master ON)
 *   C -> S  clc_setting CLS_FPS <n>      (master OFF: 10)
 *   S -> C  svc_setting SVS_EXACTFPS 1   (only a server that has it)
 *   S -> C  svc_setting SVS_FPS <rate>   (the rate chosen for THIS client)
 * SVS_FPS is not the server's sv_fps.  sv_fps is shown only when the server
 * itself reports it (status serverinfo) or it is our own built-in server.
 */

#include "client.h"
#include "server_timing.h"
#include "ping_adaptation.h"
#include "server/server.h"

#define ST_MAX_SUBSCRIBERS  8
#define ST_WAIT_MS          2000u   /* bounded wait for an answer / status */
#define ST_STATUS_COALESCE  3000u   /* another fresh status request is enough */

#if USE_FPS
_Static_assert(SVS_FPS == ST_SVS_FPS_INDEX, "SVS_FPS index");
_Static_assert(CLS_EXACTFPS == ST_SETTING_EXACTFPS, "capability index");
_Static_assert(SVS_EXACTFPS == ST_SETTING_EXACTFPS, "capability index");
_Static_assert(MAX_FRAMEDIV * BASE_FRAMERATE == ST_PROFILE_V1_MAX_RATE, "exact-v1 profile");
#endif

static cvar_t *cl_serverfps_adapt;
static cvar_t *cl_serverfps_send_adapt;
static int st_valid_updaterate;
static cvar_t *cl_serverfps_debug;
extern cvar_t *cl_updaterate;
static bool st_startup_reported; /* process/client startup, not each connection */

void CL_ServerTiming_UpdaterateChanged(cvar_t *self)
{
    int value;
    if (!st_parse_updaterate(self->string, &value)) {
        Com_WPrintf(CL_RussianDisplayEnabled()
            ? "cl_updaterate: допустимы 0, 10, 20, 30, 40, 50, 60. Сохранено %d.\n"
            : "cl_updaterate: use 0, 10, 20, 30, 40, 50, 60. Kept %d.\n",
            st_valid_updaterate);
        Cvar_SetByVar(self, va("%d", st_valid_updaterate), FROM_CODE);
        return;
    }
    st_valid_updaterate = value;
    CL_ServerTiming_SendRequest(false);
}

int CL_ServerTiming_CommandPacketFloor(int command_rate)
{
    st_rate_t rate;
    CL_ServerTiming_GetRate(&rate);
    return st_command_packet_floor(
        cl_serverfps_adapt && cl_serverfps_adapt->integer &&
        cl_serverfps_send_adapt && cl_serverfps_send_adapt->integer &&
        cls.state == ca_active && cls.netchan.protocol == PROTOCOL_VERSION_Q2PRO &&
        !Q2PROX_DemoVisualActive(), rate.rate_hz, command_rate);
}

static struct {
    /* request side (reset per map: the exchange repeats in CL_Begin) */
    bool        have_sent;
    bool        last_offer;
    int         last_fps;
    bool        exact_offered;
    unsigned    requests;
    unsigned    replies;
    int         confirmed_rate_hz; /* presentation only; retained across live toggles */
    unsigned    request_time;
    bool        fallback_sent;
    bool        warned;
    /* Beta12.1 R2: the server announced a rate we cannot represent */
    bool        fallback_pending;
    int         fallback_rate;
    unsigned    fallback_since;
    /* the first frame accepted on the current clock (rate, mode, epoch) */
    bool        clock_restart;
    bool        clock_first_set;
    int         clock_first_frame;

    /* totals for this connection (protocol_info) */
    unsigned    rejected;
    int         last_rejected_index;
    int         last_rejected_value;
    unsigned    rate_changes;

    /* clock */
    unsigned    time_epoch;
    unsigned    rate_epoch;

    /* sv_fps discovery (per connection) */
    int                 sv_fps;
    st_svfps_source_t   sv_fps_source;
    bool                status_seen;     /* a validated status arrived */
    bool                probe_done;
    unsigned            probe_time;

    /* summary (per connection, survives map changes) */
    bool        active_seen;
    unsigned    active_since;
    bool        printed;
    st_summary_t last;

    st_rate_change_fn subs[ST_MAX_SUBSCRIBERS];
    int         nsubs;
} st;

/* ------------------------------------------------------------------ */

static bool st_playback(void)
{
    return Q2PROX_DemoVisualActive();
}

static bool st_debug(void)
{
    return cl_serverfps_debug && cl_serverfps_debug->integer;
}

void CL_ServerTiming_GetRate(st_rate_t *out)
{
#if USE_FPS
    out->div = cl.frametime.div > 0 ? cl.frametime.div : 1;
    out->exact = cl.frametime_exact;
#else
    out->div = 1;
    out->exact = false;
#endif
    out->rate_hz = out->div * BASE_FRAMERATE;
}

int CL_ServerTiming_Div(void)
{
#if USE_FPS
    return cl.frametime.div > 0 ? cl.frametime.div : 1;
#else
    return 1;
#endif
}

float CL_ServerTiming_NominalIntervalMs(void)
{
    return (float)BASE_FRAMETIME / (float)CL_ServerTiming_Div();
}

int CL_ServerTiming_StatePairMs(void)
{
    int dt = cl.servertime - cl.prevservertime;
    return dt > 0 ? dt : (int)(CL_ServerTiming_NominalIntervalMs() + 0.5f);
}

unsigned CL_ServerTiming_Epoch(void)
{
    return st.time_epoch;
}

bool CL_ServerTiming_Subscribe(st_rate_change_fn fn)
{
    int i;

    if (!fn)
        return false;
    for (i = 0; i < st.nsubs; i++)
        if (st.subs[i] == fn)
            return true;
    if (st.nsubs >= ST_MAX_SUBSCRIBERS)
        return false;
    st.subs[st.nsubs++] = fn;
    return true;
}

static void st_notify(const st_rate_t *before, const st_rate_t *after)
{
    int i;

    if (before->rate_hz == after->rate_hz && before->exact == after->exact)
        return;
    st.rate_epoch++;
    st.rate_changes++;
    st.clock_restart = true;
    for (i = 0; i < st.nsubs; i++)
        st.subs[i](before, after);
    if (st_debug())
        Com_Printf("[serverfps] clock %d Hz %s -> %d Hz %s (frame %d, time %d, delta %d)\n",
                   before->rate_hz, before->exact ? "exact" : "legacy",
                   after->rate_hz, after->exact ? "exact" : "legacy",
                   cl.frame.number, cl.servertime, cl.serverdelta);
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */

static void st_reset_map(void)
{
    st.have_sent = false;
    st.last_offer = false;
    st.last_fps = 0;
    st.exact_offered = false;
    st.requests = 0;
    st.replies = 0;
    st.confirmed_rate_hz = 0;
    st.request_time = 0;
    st.fallback_sent = false;
    st.warned = false;
    st.fallback_pending = false;
    st.fallback_rate = 0;
    st.fallback_since = 0;
    st.clock_restart = true;
    /* the bounded wait restarts with every map: the exchange does */
    st.active_seen = false;
}

void CL_ServerTiming_OnServerData(void)
{
    /* CL_ClearState has wiped cl: legacy 10 Hz until the server answers the
     * request CL_Begin is about to send. */
    cl.prevservertime = cl.servertime - BASE_FRAMETIME;
    st_reset_map();
    st.time_epoch++;
}

void CL_ServerTiming_OnDisconnect(void)
{
    st_rate_change_fn subs[ST_MAX_SUBSCRIBERS];
    int nsubs = st.nsubs;
    unsigned epoch = st.time_epoch;

    memcpy(subs, st.subs, sizeof(subs));
    memset(&st, 0, sizeof(st));
    memcpy(st.subs, subs, sizeof(subs));
    st.nsubs = nsubs;
    st.time_epoch = epoch + 1;
}

/* ------------------------------------------------------------------ */
/* negotiation                                                         */

void CL_ServerTiming_SendRequest(bool force)
{
#if USE_FPS
    st_request_t r = st_build_request(cls.netchan.protocol == PROTOCOL_VERSION_Q2PRO,
                                      cls.state >= ca_connected, st_playback(),
                                      cl_serverfps_adapt && cl_serverfps_adapt->integer,
                                      cl_updaterate ? cl_updaterate->integer : 0);

    if (!r.send)
        return;
    if (!force && st.have_sent && r.offer_exact == st.last_offer && r.fps == st.last_fps)
        return;     /* the effective request did not change */

    /* The capability MUST precede CLS_FPS: the server decides the rate while
     * parsing CLS_FPS (contract 3.3). */
    if (r.offer_exact) {
        MSG_WriteByte(clc_setting);
        MSG_WriteShort(CLS_EXACTFPS);
        MSG_WriteShort(ST_EXACT_CAPABILITY_V1);
    }
    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_FPS);
    MSG_WriteShort(r.fps);
    MSG_FlushTo(&cls.netchan.message);

    st.have_sent = true;
    st.last_offer = r.offer_exact;
    st.last_fps = r.fps;
    st.exact_offered |= r.offer_exact;
    st.requests++;
    st.request_time = cls.realtime;

    if (st_debug())
        Com_Printf("[serverfps] sent%s CLS_FPS %d (request %u)\n",
                   r.offer_exact ? " CLS_EXACTFPS 1 +" : "", r.fps, st.requests);
#else
    (void)force;
#endif
}

#if USE_FPS
/* `before` is the clock as it was before this setting: a clock-mode flip
 * (legacy -> exact) is a real change even at the same rate. */
static void st_apply_rate_from(const st_rate_t *before, int value)
{
    st_rate_t after;

    cl.frametime = Com_ComputeFrametime(value);
    if (!cl.frametime_exact) {
        cl.frametime_inv = cl.frametime.div * BASE_1_FRAMETIME;
        cl.prevservertime = cl.servertime - cl.frametime.time;
    }

    /* fix time delta: the next snapshot never lands at or before the
     * current servertime */
    if (cls.state == ca_active) {
        if (cl.frametime_exact)
            cl.serverdelta = st_realign_exact(cl.frame.number, cl.servertime,
                                              cl.frametime.div);
        else
            cl.serverdelta = st_realign_legacy(cl.frame.number, cl.servertime,
                                               cl.frametime.time, cl.frametime.div);
    }

    Com_DPrintf("client framediv=%d time=%d delta=%d\n",
                cl.frametime.div, cl.servertime, cl.serverdelta);

    CL_ServerTiming_GetRate(&after);
    st_notify(before, &after);
}

static void st_apply_rate(int value)
{
    st_rate_t before;

    CL_ServerTiming_GetRate(&before);
    st_apply_rate_from(&before, value);
}

static void st_send_fallback(void)
{
    if (st.fallback_sent || cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO ||
        cls.state < ca_connected)
        return;
    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_FPS);
    MSG_WriteShort(BASE_FRAMERATE);
    MSG_FlushTo(&cls.netchan.message);
    st.fallback_sent = true;
    st.requests++;
    st.request_time = cls.realtime;
    /* the effective request is now the fallback, report it as such */
    st.have_sent = true;
    st.last_offer = false;
    st.last_fps = BASE_FRAMERATE;
    if (st_debug())
        Com_Printf("[serverfps] sent fallback CLS_FPS 10 (request %u)\n", st.requests);
}
#endif

/* Beta12.1 R2: the bounded end of an unsupported-rate episode. */
static void st_fallback_failed(void)
{
    int rate = st.fallback_rate;

    st.fallback_pending = false;     /* one error, never a loop */
    Com_Error(ERR_DROP, CL_RussianDisplayEnabled()
              ? "[%s] Частота соединения не согласована.\n  Сервер сообщил неподдерживаемые %d Гц; ответа на запрос 10 Гц нет."
              : "[%s] Connection rate not agreed.\n  Server reported unsupported %d Hz; no reply to the 10 Hz request.",
              NET_AdrToString(&cls.serverAddress), rate);
}

void CL_ServerTiming_ParseSetting(int index, int value)
{
#if USE_FPS
    st_setting_ctx_t ctx = { st_playback(), st.exact_offered, ST_PROFILE_V1_MAX_RATE };
    st_setting_verdict_t v = st_classify_setting(index, value, &ctx);

    if (v != ST_SETTING_UNKNOWN && st_debug())
        Com_Printf("[serverfps] received %s %d (frame %d)\n",
                   index == ST_SETTING_EXACTFPS ? "SVS_EXACTFPS" : "SVS_FPS",
                   value, cl.frame.number);

    switch (v) {
    case ST_SETTING_EXACT_ACCEPT:
        if (!cl.frametime_exact) {
            st_rate_t before;

            CL_ServerTiming_GetRate(&before);
            cl.frametime_exact = true;
            /* same rate, new clock: realign now; the SVS_FPS that follows in
             * the same exchange realigns again (idempotent). */
            st_apply_rate_from(&before, cl.frametime.div * BASE_FRAMERATE);
        }
        break;
    case ST_SETTING_RATE_ACCEPT:
        if (value > st.confirmed_rate_hz)
            st.confirmed_rate_hz = value;
        if (st.replies < st.requests)
            st.replies++;
        st.fallback_pending = false;     /* a usable clock again */
        st_apply_rate(value);
        break;
    case ST_SETTING_RATE_REJECT:
        if (st.replies < st.requests)
            st.replies++;
        st.rejected++;
        st.last_rejected_index = index;
        st.last_rejected_value = value;
        if (!st.fallback_pending) {
            /* Controlled path (R2): never decode frames on a clock the
             * server did not announce and never clamp an unsupported rate.
             * Hold the world clock, ask once for the rate every server
             * supports, and end the episode within ST_WAIT_MS. */
            st.fallback_pending = true;
            st.fallback_rate = value;
            st.fallback_since = cls.realtime;
            if (!st.warned) {
                bool ru = CL_RussianDisplayEnabled();
                st_summary_t warning = {0};
                char block[768];
                warning.rate_state = ST_RATE_FALLBACK;
                warning.invalid_rate = value;
                warning.requested_fps = BASE_FRAMERATE;
                warning.adapt = cl_serverfps_adapt && cl_serverfps_adapt->integer;
                st_format_summary(block, sizeof(block), &warning, ru);
                Com_WPrintf("[%s] %s", NET_AdrToString(&cls.serverAddress), block);
                st.warned = true;
            }
            st_send_fallback();
        }
        break;
    case ST_SETTING_EXACT_REJECT:
        st.rejected++;
        st.last_rejected_index = index;
        st.last_rejected_value = value;
        break;
    case ST_SETTING_PLAYBACK:
    case ST_SETTING_UNKNOWN:
    default:
        break;
    }
#else
    (void)index;
    (void)value;
#endif
}

/* ------------------------------------------------------------------ */
/* the clock                                                           */

static void st_clock_for(int framenum, st_clock_t *c, st_clock_verdict_t *v)
{
#if USE_FPS
    *v = st_frame_clock(framenum, CL_ServerTiming_Div(), cl.frametime.time,
                        cl.frametime_exact, c);
#else
    *v = st_frame_clock(framenum, 1, BASE_FRAMETIME, false, c);
#endif
}

void CL_ServerTiming_AcceptFrame(void)
{
    st_clock_t c;
    st_clock_verdict_t v;
    server_frame_t *slot;
    bool held = false;

    if (st.fallback_pending) {
        if (cls.realtime - st.fallback_since >= ST_WAIT_MS) {
            st_fallback_failed();
            return;
        }
        /* R2: the frame is parsed (entities, prediction stay alive) but it
         * carries no time on an unannounced clock: world time is held. */
        held = true;
        st.clock_restart = true;
    }

    if (!held) {
        st_clock_for(cl.frame.number - cl.serverdelta, &c, &v);
        if (v == ST_CLOCK_BACKWARDS)
            Com_Error(ERR_DROP, "%s: server time went backwards", "CL_DeltaFrame");
        if (v == ST_CLOCK_OVERFLOW)
            Com_Error(ERR_DROP, "%s: server time overflowed", "CL_DeltaFrame");

        cl.servertime = c.servertime;
        cl.prevservertime = c.prevservertime;
        // Only the destination DM2 snapshot gets its clock accepted
        // during a seek. Rebase item timers on that clock.
        if (cls.demo.seeking)
            CL_ResetDemoTimers(0);
#if USE_FPS
        if (cl.frametime_exact)
            cl.frametime_inv = c.inv;
        cl.keyservertime = c.keyservertime;
#endif
    }

    if (st.clock_restart || !st.clock_first_set) {
        st.clock_first_frame = cl.frame.number;
        st.clock_first_set = true;
        st.clock_restart = held;     /* a held frame never starts a clock */
    }

    /* Stamp the accepted frame so history consumers never re-derive its time
     * from a later rate (Network God jitter ring). */
    cl.frame.servertime = cl.servertime;
    cl.frame.time_epoch = st.time_epoch;
    slot = &cl.frames[cl.frame.number & UPDATE_MASK];
    if (slot->number == cl.frame.number) {
        slot->servertime = cl.servertime;
        slot->time_epoch = st.time_epoch;
    }
}

/* true when the previous accepted frame and this one were both timed on the
 * current clock: no rate/mode change, map or held frame between them */
bool CL_ServerTiming_PairOnOneClock(void)
{
    return st.clock_first_set && !st.clock_restart && !st.fallback_pending &&
           cl.frame.number - 1 >= st.clock_first_frame;
}

int CL_ServerTiming_FrameTime(int frame_number)
{
    st_clock_t c;
    st_clock_verdict_t v;

    st_clock_for(frame_number - cl.serverdelta, &c, &v);
    return v == ST_CLOCK_OK ? c.servertime : cl.servertime;
}

/* ------------------------------------------------------------------ */
/* sv_fps discovery and the per-connection summary                     */

static bool st_remote(void)
{
    return !NET_IsLocalAddress(&cls.serverAddress) && !sv_running->integer;
}

void CL_ServerTiming_OnServerStatus(const netadr_t *from, const char *info)
{
    const char *s;
    int v;

    if (!from || !info || cls.state < ca_connected || st_playback())
        return;
    if (!NET_IsEqualAdr(from, &cls.serverAddress))
        return;
    st.status_seen = true;
    s = Info_ValueForKey(info, "sv_fps");
    if (!s || !*s)
        return;
    v = Q_atoi(s);
    if (v < 1 || v > 1000)
        return;
    st.sv_fps = v;
    st.sv_fps_source = ST_SVFPS_STATUS;
}

static void st_current_summary(st_summary_t *s)
{
    st_rate_t r;

    CL_ServerTiming_GetRate(&r);
    memset(s, 0, sizeof(*s));
    s->adapt = cl_serverfps_adapt && cl_serverfps_adapt->integer;
    s->requested_fps = st.last_fps;
    s->rate_hz = r.rate_hz;
    s->confirmed_rate_hz = st.confirmed_rate_hz;
    s->exact = r.exact;

    if (cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO) {
        s->rate_state = ST_RATE_NO_NEGOTIATION;
    } else if (st.fallback_pending) {
        s->rate_state = ST_RATE_FALLBACK;
        s->invalid_rate = st.fallback_rate;
    } else if (st.replies > 0 && st.replies >= st.requests) {
        s->rate_state = ST_RATE_ACKED;
    } else if (cls.realtime - st.request_time < ST_WAIT_MS) {
        /* the bounded wait runs from the LATEST request: a live toggle
         * waits for its own answer, not for the connection's first one */
        s->rate_state = ST_RATE_PENDING;
    } else if (!st.last_offer && st.last_fps == BASE_FRAMERATE && r.rate_hz == BASE_FRAMERATE) {
        /* Master OFF on a server without variable rates: 10 Hz IS the
         * protocol default and the established rate, nothing to confirm.
         * An ignored live downgrade from a higher rate is NO_ANSWER (R3). */
        s->rate_state = ST_RATE_ACKED;
    } else {
        s->rate_state = ST_RATE_NO_ANSWER;
    }

#if USE_FPS
    /* Our own server writes its ACTUAL rate back into sv_fps when a map
     * starts (src/server/init.c set_frame_time), not the requested one. */
    if (!st_remote() && sv_running->integer && Cvar_VariableInteger("sv_fps") > 0) {
        s->sv_fps = Cvar_VariableInteger("sv_fps");
        s->sv_fps_source = ST_SVFPS_LOCAL;
    } else
#endif
    if (st.sv_fps_source != ST_SVFPS_UNKNOWN) {
        s->sv_fps = st.sv_fps;
        s->sv_fps_source = st.sv_fps_source;
    }
}

void CL_ServerTiming_Frame(void)
{
    st_summary_t s;
    unsigned waited;
    char line[768];

    /* First client frame runs after startup configs and command-line settings.
     * Report the saved local policy even when no server is connected. */
    if (!st_startup_reported && cl_serverfps_adapt) {
        bool ru = CL_RussianDisplayEnabled();
        st_startup_reported = true;
        st_format_policy(line, sizeof(line), cl_serverfps_adapt->integer != 0,
                         cl_updaterate ? Q_clip(cl_updaterate->integer, 0, ST_PROFILE_V1_MAX_RATE) : 0, ru);
        Com_Printf("%s", line);
    }

    if (st.fallback_pending && cls.state >= ca_connected &&
        cls.realtime - st.fallback_since >= ST_WAIT_MS) {
        st_fallback_failed();
        return;
    }

    if (cls.state != ca_active || st_playback())
        return;

    if (!st.active_seen) {
        st.active_seen = true;
        st.active_since = cls.realtime;
    }
    waited = cls.realtime - st.active_since;

    /* One bounded asynchronous sv_fps discovery per connection.  Coalesced
     * with any other fresh status request to the same server (live timers,
     * Network God, Ping adaptation, the browser). */
    if (!st.probe_done && st_remote()) {
        st.probe_done = true;
        st.probe_time = cls.realtime;
        if (!CL_HasRecentServerStatusRequest(&cls.serverAddress, ST_STATUS_COALESCE,
                                             CL_PingAdapt_RequestGeneration()))
            CL_ServerTimingSendStatus(&cls.serverAddress);
    }

    st_current_summary(&s);

    if (s.rate_state == ST_RATE_PENDING)
        return;                         /* not final yet */
    if (!st.printed && st_remote() && !st.status_seen && waited < ST_WAIT_MS)
        return;                         /* give sv_fps its bounded chance */
    st_format_summary(line, sizeof(line), &s, CL_RussianDisplayEnabled());
    if (st.printed) {
        char previous[768];
        st_format_summary(previous, sizeof(previous), &st.last, CL_RussianDisplayEnabled());
        if (!strcmp(line, previous)) {
            st.last = s;
            return; /* no repeated notice for status/clock metadata alone */
        }
    }
    Com_Printf("[%s] %s", NET_AdrToString(&cls.serverAddress), line);
    st.last = s;
    st.printed = true;
}

/* ------------------------------------------------------------------ */
/* protocol_info                                                       */

static void st_info_row(const char *label, const char *fmt, ...)
{
    char value[192], line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(value, sizeof(value), fmt, ap);
    va_end(ap);
    st_format_field(line, sizeof(line), label, value);
    Com_Printf("%s", line);
}

void CL_ServerTiming_PrintInfo(bool ru)
{
    st_rate_t r;
    st_summary_t s;
    const char *source;
    char line[1024];
    CL_ServerTiming_GetRate(&r);
    if (cls.demo.playback) source = ru ? "демо DM2 (10 Гц)" : "DM2 demo (10 Hz)";
    else if (MVD_IsDemoPlaying()) source = ru ? "демо MVD (10 Гц)" : "MVD demo (10 Hz)";
    else if (cls.state < ca_connected) source = ru ? "нет подключения" : "not connected";
    else if (cl.serverstate == ss_broadcast) source = ru ? "трансляция MVD/GTV" : "live MVD/GTV stream";
    else if (!st_remote()) source = ru ? "локальный сервер" : "local server";
    else source = ru ? "сетевое подключение" : "network connection";
    st_info_row(ru ? "Источник" : "Source", "%s", source);
    if (cls.state < ca_connected || Q2PROX_DemoVisualActive()) {
        st_format_policy(line, sizeof(line), cl_serverfps_adapt && cl_serverfps_adapt->integer,
                         cl_updaterate ? cl_updaterate->integer : 0, ru);
        Com_Printf("%s", line);
        st_info_row(ru ? "Кадры мира" : "Snapshot rate", "%d %s", r.rate_hz, ru ? "Гц" : "Hz");
        st_info_row(ru ? "Синхронизация" : "Timing", "%s", r.exact ? "exact-v1" : "legacy");
        return;
    }
    st_current_summary(&s);
    st_format_summary(line, sizeof(line), &s, ru);
    Com_Printf("[%s] %s", NET_AdrToString(&cls.serverAddress), line);
    Com_Printf(ru ? "Диагностика соединения\n" : "Connection details\n");
    st_format_policy(line, sizeof(line), s.adapt,
                     cl_updaterate ? cl_updaterate->integer : 0, ru);
    Com_Printf("%s", line);
    if (s.confirmed_rate_hz > 0)
        st_info_row(ru ? "Подтверждено" : "Confirmed rate", "%d %s", s.confirmed_rate_hz, ru ? "Гц" : "Hz");
    if (s.sv_fps_source != ST_SVFPS_UNKNOWN && s.sv_fps > 0)
        st_info_row("sv_fps", "%d %s", s.sv_fps, ru ? "Гц" : "Hz");
    st_info_row("CLS_FPS", "%d", st.last_fps);
    st_info_row("CLS_EXACTFPS", "%d", st.last_offer ? 1 : 0);
    st_info_row(ru ? "Запросы / ответы" : "Requests / replies", "%u / %u", st.requests, st.replies);
    if (st.fallback_pending) {
        st_info_row(ru ? "Удержание мира" : "World time held", "%u / %u %s",
                    cls.realtime - st.fallback_since, ST_WAIT_MS, ru ? "мс" : "ms");
    }
    st_info_row(ru ? "Делитель" : "Divisor", "%d", r.div);
    st_info_row(ru ? "Шкала времени" : "Clock", "%s", r.exact ? "exact-v1" : "legacy");
    st_info_row(ru ? "Источник sv_fps" : "sv_fps source", "%s",
                s.sv_fps_source == ST_SVFPS_LOCAL ? (ru ? "встроенный сервер" : "built-in server") :
                s.sv_fps_source == ST_SVFPS_STATUS ? (ru ? "ответ status" : "status reply") :
                st.status_seen ? (ru ? "в status не опубликован" : "not published in status") :
                                 (ru ? "ответ status не получен" : "no status reply"));
    st_info_row(ru ? "Время сервера" : "Server time", "%d %s", cl.servertime, ru ? "мс" : "ms");
    st_info_row(ru ? "Предыдущий кадр" : "Previous frame", "%d %s", cl.prevservertime, ru ? "мс" : "ms");
    st_info_row(ru ? "Смещение шкалы кадров" : "Frame clock offset", "%d", cl.serverdelta);
    st_info_row(ru ? "Смены частоты/шкалы" : "Rate/clock transitions", "%u", st.rate_changes);
    if (CL_CommandPacketCapBypassed())
        st_info_row(ru ? "Лимит пакетов" : "Packet cap", "%d (%s)",
                    Cvar_VariableInteger("cl_maxpackets"),
                    ru ? "не ограничивает новые команды fixedmove" : "fresh fixedmove commands bypass it");
    else
        st_info_row(ru ? "Лимит пакетов: задан / рабочий" : "Packet cap: saved / effective",
                    "%d / %d (%s)", Cvar_VariableInteger("cl_maxpackets"), CL_EffectiveMaxPackets(),
                    ru ? "0 = без лимита" : "0 = unlimited");
    st_info_row(ru ? "Штатный темп команд" : "Nominal command rate", "%d Hz", CL_NominalCommandRate());
    st_info_row(ru ? "Отказы" : "Rejected settings", "%u", st.rejected);
    if (st.rejected)
        st_info_row(ru ? "Последний отказ" : "Last rejection", "%d = %d", st.last_rejected_index, st.last_rejected_value);
}

/* ------------------------------------------------------------------ */

static void cl_serverfps_adapt_changed(cvar_t *self)
{
    /* Report the local choice immediately, before requesting/awaiting a new
     * server rate. Initial config loading is reported once by the first frame. */
    if (st_startup_reported && !st_playback()) {
        bool ru = CL_RussianDisplayEnabled();
        char policy[256];
        st_format_policy(policy, sizeof(policy), self->integer != 0,
                         cl_updaterate ? Q_clip(cl_updaterate->integer, 0, ST_PROFILE_V1_MAX_RATE) : 0, ru);
        Com_Printf("%s", policy);
    }
    CL_ServerTiming_SendRequest(false);
}

void CL_ServerTiming_Init(void)
{
    st_startup_reported = false;
    cl_serverfps_adapt = Cvar_Get("cl_serverfps_adapt", "0",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_serverfps_adapt->changed = cl_serverfps_adapt_changed;
    cl_serverfps_send_adapt = Cvar_Get("cl_serverfps_send_adapt", "1",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* session-only diagnostic (q2prox_session_only_registry.c) */
    cl_serverfps_debug = Cvar_Get("cl_serverfps_debug", "0", 0);
}
