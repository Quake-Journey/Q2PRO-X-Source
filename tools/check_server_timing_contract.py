#!/usr/bin/env python3
"""Q2PRO-X Beta12.1 adaptive server snapshot rate: compiled contract fixture.

Compiles the PRODUCTION snapshot-clock owner (src/client/server_timing_core.c
and the engine glue src/client/server_timing.c, the latter against minimal
engine stubs) and drives it through the cases of the Beta12.1 TZ section 10:

  * exact clock at 10/20/30/40/50/60 Hz and the internal 100 Hz profile,
    first frames, whole seconds, a long run, negative offsets, inverse,
    overflow/backwards verdicts, the legacy clock bit-for-bit;
  * request bytes for master OFF / ON / other protocols / playback, with the
    capability strictly before CLS_FPS;
  * acknowledgements: exact peer at every supported rate, legacy peer, GCD
    reduced answer, malformed / out-of-profile / unsolicited settings and the
    one-shot 10 Hz fallback, demo playback;
  * live transitions 10<->20<->30<->60, duplicate answers, rapid ON/OFF/ON:
    time never goes backwards, delta stays key-frame aligned, exactly one
    notification per real change;
  * frame stamps and epochs; the per-connection summary line (RU/EN);
  * equal real-time filter conversions used by LagHax and the view sway.

This is a PARSER/CLOCK fixture with a fake transport; it is not end-to-end
interoperability with a DosZone server (that is the native check).

--red mutates copies of the production sources one defect at a time and
requires every mutation to FAIL (controlled RED), then GREEN on the originals.

usage: check_server_timing_contract.py --out DIR [--red]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = 'gcc' if os.name == 'nt' else 'cc'
NOWIN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)

CORE_C = ROOT / 'src/client/server_timing_core.c'
CORE_H = ROOT / 'src/client/server_timing_core.h'
GLUE_C = ROOT / 'src/client/server_timing.c'
GLUE_H = ROOT / 'src/client/server_timing.h'
UTILS_H = ROOT / 'inc/common/utils.h'
PROTO_H = ROOT / 'inc/common/protocol.h'


def production_compute_frametime() -> str:
    src = UTILS_H.read_text(encoding='utf-8')
    m = re.search(r'typedef struct \{\s*int\s+time;.*?\} frametime_t;', src, re.S)
    f = re.search(r'static inline frametime_t Com_ComputeFrametime\(int rate\)\s*\{.*?\n\}', src, re.S)
    assert m and f, 'Com_ComputeFrametime not found in utils.h'
    return m.group(0) + '\n' + f.group(0) + '\n'


def protocol_values() -> dict:
    src = PROTO_H.read_text(encoding='utf-8')
    cls = src[src.index('typedef enum {', src.index('CLS_NOGUN') - 200):src.index('} clientSetting_t;')]
    names = re.findall(r'^\s*(CLS_[A-Z]+)', cls, re.M)
    assert names[:5] == ['CLS_NOGUN', 'CLS_NOBLEND', 'CLS_RECORDING', 'CLS_PLAYERUPDATES', 'CLS_FPS'], names
    svs = src[src.index('SVS_PLAYERUPDATES') - 60:src.index('} serverSetting_t;')]
    assert re.findall(r'^\s*(SVS_[A-Z]+)', svs, re.M)[:2] == ['SVS_PLAYERUPDATES', 'SVS_FPS']
    assert re.search(r'#define CLS_EXACTFPS\s+0x4458', src) and re.search(r'#define SVS_EXACTFPS\s+0x4458', src)
    assert re.search(r'#define\s+MAX_FRAMEDIV\s+6', (ROOT / 'inc/shared/shared.h').read_text(encoding='utf-8'))
    return {'CLS_FPS': 4, 'SVS_FPS': 1}


STUB_CLIENT_H = r'''
#pragma once
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USE_FPS 1
#define BASE_FRAMERATE 10
#define BASE_FRAMETIME 100
#define BASE_1_FRAMETIME 0.01f
#define MAX_FRAMEDIV 6
#define UPDATE_BACKUP 16
#define UPDATE_MASK (UPDATE_BACKUP - 1)
#define PROTOCOL_VERSION_Q2PRO 36
#define clc_setting 9
#define CLS_FPS 4
#define CLS_EXACTFPS 0x4458
#define SVS_FPS 1
#define SVS_EXACTFPS 0x4458
#define CVAR_ARCHIVE 1
#define CVAR_Q2PROXCFG_GLOBAL (1 << 16)
#define ERR_DROP 1
#define FROM_CODE 0
#define ss_broadcast 4
#define Q_clip(a, b, c) ((a) < (b) ? (b) : (a) > (c) ? (c) : (a))
#define Q_atoi(s) atoi(s)

typedef struct cvar_s { const char *name; int integer; int flags; void (*changed)(struct cvar_s *); const char *string; } cvar_t;
@FRAMETIME@
typedef enum { ca_uninitialized, ca_disconnected, ca_challenging, ca_connecting, ca_connected,
               ca_loading, ca_precached, ca_active, ca_cinematic } connstate_t;
typedef enum { NA_UNSPECIFIED, NA_LOOPBACK, NA_IP } netadrtype_t;
typedef struct { int type; unsigned ip; unsigned short port; } netadr_t;
typedef struct { bool valid; int number; int servertime; unsigned time_epoch; } server_frame_t;

typedef struct {
    frametime_t frametime; float frametime_inv; bool frametime_exact;
    int servertime, prevservertime, serverdelta, keyservertime, serverstate;
    server_frame_t frame, frames[UPDATE_BACKUP];
} client_state_t;
typedef struct {
    int state; unsigned realtime;
    struct { int protocol; int message; } netchan;
    netadr_t serverAddress;
    struct { int playback, seeking; } demo;
} client_static_t;

extern client_state_t cl;
extern client_static_t cls;
extern cvar_t *sv_running;
extern bool fx_playback, fx_ru;
void CL_ResetDemoTimers(int mvd_frame);

void MSG_WriteByte(int c);
void MSG_WriteShort(int c);
void MSG_FlushTo(int *buf);
void Com_Printf(const char *fmt, ...);
void Com_WPrintf(const char *fmt, ...);
void Com_DPrintf(const char *fmt, ...);
void Com_Error(int code, const char *fmt, ...);
cvar_t *Cvar_Get(const char *name, const char *value, int flags);
void Cvar_SetByVar(cvar_t *c, const char *s, int from);
bool CL_CommandPacketCapBypassed(void);
int CL_EffectiveMaxPackets(void);
int CL_NominalCommandRate(void);
int Cvar_VariableInteger(const char *name);
const char *Info_ValueForKey(const char *s, const char *key);
char *va(const char *fmt, ...);
static inline bool Q2PROX_DemoVisualActive(void) { return fx_playback; }
static inline bool CL_RussianDisplayEnabled(void) { return fx_ru; }
static inline bool NET_IsLocalAddress(const netadr_t *a) { return a->type == NA_LOOPBACK; }
static inline bool NET_IsEqualAdr(const netadr_t *a, const netadr_t *b)
{ return a->type == b->type && a->ip == b->ip && a->port == b->port; }
static inline const char *NET_AdrToString(const netadr_t *a)
{ static char text[64]; snprintf(text, sizeof(text), "%u.%u.%u.%u:%u", a->ip >> 24,
    (a->ip >> 16) & 255, (a->ip >> 8) & 255, a->ip & 255, a->port); return text; }
bool CL_HasRecentServerStatusRequest(const netadr_t *adr, unsigned max_age_ms, unsigned generation);
'''

STUB_PA_H = 'unsigned CL_PingAdapt_RequestGeneration(void);\n'
STUB_SERVER_H = 'static inline bool MVD_IsDemoPlaying(void) { return false; }\n'

HARNESS = r'''
#include "client.h"
#include "server_timing.h"
#include <math.h>

client_state_t cl;
client_static_t cls;
cvar_t *cl_updaterate;
static cvar_t cv_running = { "sv_running", 0, 0, NULL, "0" };
cvar_t *sv_running = &cv_running;
bool fx_playback, fx_ru = true;
static int demo_resets;
void CL_ResetDemoTimers(int frame) { if (!frame) demo_resets++; }
static bool fx_packet_bypass;

static int wire[64], nwire, flushes, status_sent, errors;
static char out[8192];
static int fails;
static cvar_t cvars[16]; static int ncvars;

#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

void MSG_WriteByte(int c) { wire[nwire++] = c; }
void MSG_WriteShort(int c) { wire[nwire++] = c; }
void MSG_FlushTo(int *buf) { (void)buf; flushes++; }
static void outv(const char *fmt, va_list ap) { size_t n = strlen(out); vsnprintf(out + n, sizeof(out) - n, fmt, ap); }
void Com_Printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); outv(fmt, ap); va_end(ap); }
void Com_WPrintf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); outv(fmt, ap); va_end(ap); }
void Com_DPrintf(const char *fmt, ...) { (void)fmt; }
void Com_Error(int code, const char *fmt, ...) { (void)code; (void)fmt; errors++; }
cvar_t *Cvar_Get(const char *name, const char *value, int flags)
{ for (int i = 0; i < ncvars; i++) if (!strcmp(cvars[i].name, name)) return &cvars[i];
  cvar_t *c = &cvars[ncvars++]; c->name = name; c->integer = atoi(value); c->flags = flags; c->string = value; return c; }
void Cvar_SetByVar(cvar_t *c, const char *s, int from) { (void)from; c->integer = atoi(s); c->string = s; }
bool CL_CommandPacketCapBypassed(void) { return fx_packet_bypass; }
int CL_EffectiveMaxPackets(void) { return 100; }
int CL_NominalCommandRate(void) { return 100; }
static cvar_t *cv(const char *n) { return Cvar_Get(n, "0", 0); }
int Cvar_VariableInteger(const char *name) { return cv(name)->integer; }
static char infobuf[256];
const char *Info_ValueForKey(const char *s, const char *key)
{ char pat[64]; snprintf(pat, sizeof(pat), "\\%s\\", key); const char *p = strstr(s, pat);
  infobuf[0] = 0; if (!p) return infobuf; p += strlen(pat); size_t i = 0;
  while (*p && *p != '\\' && i < sizeof(infobuf) - 1)
      infobuf[i++] = *p++;
  infobuf[i] = 0;
  return infobuf; }
char *va(const char *fmt, ...) { static char b[256]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap); return b; }
bool CL_HasRecentServerStatusRequest(const netadr_t *a, unsigned m, unsigned g) { (void)a; (void)m; (void)g; return false; }
unsigned CL_PingAdapt_RequestGeneration(void) { return 1; }
void CL_ServerTimingSendStatus(const netadr_t *adr) { (void)adr; status_sent++; }

static int notes; static st_rate_t note_before, note_after;
static void on_change(const st_rate_t *b, const st_rate_t *a) { notes++; note_before = *b; note_after = *a; }

/* ---- emulation of the engine call sites that stay outside the owner ---- */
static void connect_fresh(int protocol, int adapt, int updaterate)
{
    CL_ServerTiming_OnDisconnect();
    memset(&cl, 0, sizeof(cl));
    cls.state = ca_connected; cls.netchan.protocol = protocol; cls.realtime = 1000;
    cls.serverAddress = (netadr_t){ NA_IP, 0x01020304, 27912 };
    cv("cl_serverfps_adapt")->integer = adapt;
    cl_updaterate->integer = updaterate;
    /* CL_ParseServerData */
    cl.frametime = Com_ComputeFrametime(BASE_FRAMERATE);
    cl.frametime_inv = cl.frametime.div * BASE_1_FRAMETIME;
    CL_ServerTiming_OnServerData();
    nwire = 0; flushes = 0; notes = 0; out[0] = 0;
}
static void begin(void) { cls.state = ca_precached; CL_ServerTiming_SendRequest(true); }
static void accept(int number)
{
    server_frame_t f = { true, number, 0, 0 };
    cl.frames[number & UPDATE_MASK] = f;
    cl.frame = f;
    if (cls.state == ca_precached) {         /* set_active_state */
        cls.state = ca_active;
        cl.serverdelta = number - number % cl.frametime.div;
        cl.servertime = 0;
    }
    CL_ServerTiming_AcceptFrame();
}
static void setting(int index, int value) { CL_ServerTiming_ParseSetting(index, value); }

/* ---------------------------------------------------------------------- */

static const char *field(const char *text, const char *label, const char *value)
{
    char row[256];
    st_format_field(row, sizeof(row), label, value);
    return strstr(text, row);
}

static void test_table_layout(void)
{
    for (int ru=0;ru<2;ru++) for (int state=ST_RATE_ACKED;state<=ST_RATE_FALLBACK;state++) {
        st_summary_t v={0}; char block[1024],tiny[8];
        v.rate_state=state;v.rate_hz=60;v.confirmed_rate_hz=60;v.invalid_rate=100;
        v.adapt=true;v.exact=true;
        size_t n=st_format_summary(block,sizeof(block),&v,ru);
        CHECK(n==strlen(block) && n && block[n-1]=='\n',"complete notice");
        CHECK(!strchr(block,'|'),"ordinary notice is not a table");
        unsigned columns=0,lines=0;
        for(const unsigned char *p=(const unsigned char*)block;*p;p++) {
            if(*p=='\n') { CHECK(columns<=90,"bounded line: %u",columns);lines++;columns=0; }
            else if((*p & 0xc0)!=0x80) columns++;
        }
        CHECK(lines==(state==ST_RATE_ACKED || state==ST_RATE_NO_NEGOTIATION ? 1u : 2u),"only exceptional states add a second line");
        st_format_summary(tiny,sizeof(tiny),&v,ru);CHECK(tiny[7]==0,"bounded truncation");
    }
}

static void test_auto_request_text(void)
{
    st_summary_t v={0};char b[1024],expected[128];
    v.adapt=true;v.confirmed_rate_hz=60;v.sv_fps_source=ST_SVFPS_STATUS;v.sv_fps=60;
    v.rate_state=ST_RATE_ACKED;
    for(int ru=0;ru<2;ru++) for(int rate=10;rate<=60;rate+=10) {
        v.rate_hz=rate;st_format_summary(b,sizeof(b),&v,ru);
        snprintf(expected,sizeof(expected),ru ? "Частота соединения: %d Гц\n" : "Connection rate: %d Hz\n",rate);
        CHECK(!strcmp(b,expected),"exactly one actual rate, not historical/server sv_fps: [%s]",b);
    }
    v.rate_hz=10;v.confirmed_rate_hz=0;v.rate_state=ST_RATE_NO_ANSWER;
    st_format_summary(b,sizeof(b),&v,true);
    CHECK(!strcmp(b,"Частота соединения: 10 Гц\n"),"fresh no-answer uses standard10 without redundant status: [%s]",b);
    v.rate_state=ST_RATE_PENDING;st_format_summary(b,sizeof(b),&v,false);
    CHECK(strstr(b,"Awaiting the server rate-change reply"),"pending reply remains explicit");
    v.rate_hz=60;v.confirmed_rate_hz=60;v.rate_state=ST_RATE_NO_ANSWER;v.adapt=false;v.requested_fps=10;
    st_format_summary(b,sizeof(b),&v,true);
    CHECK(strstr(b,"Частота соединения: 60 Гц\n") && strstr(b,"не подтвердил переход на 10 Гц"),"ignored live downgrade must not claim10: [%s]",b);
}

static void test_startup_policy(void)
{
    cls.state=ca_disconnected;nwire=0;out[0]=0;
    cv("cl_serverfps_adapt")->integer=1;cl_updaterate->integer=0;CL_ServerTiming_Frame();
    CHECK(!strcmp(out,"Поддержка частоты сервера выше 10 Гц: включена (авто, до 60 Гц).\n"),"one unambiguous startup sentence: [%s]",out);
    out[0]=0;CL_ServerTiming_Frame();CL_ServerTiming_OnDisconnect();CL_ServerTiming_Frame();
    CHECK(!out[0] && !nwire,"startup once and no network request");
    cv("cl_serverfps_adapt")->integer=0;fx_ru=false;CL_ServerTiming_Init();out[0]=0;CL_ServerTiming_Frame();
    CHECK(!strcmp(out,"Support for server rates above 10 Hz: disabled.\n"),"EN OFF policy: [%s]",out);
    cv("cl_serverfps_adapt")->integer=1;cl_updaterate->integer=30;CL_ServerTiming_Init();out[0]=0;CL_ServerTiming_Frame();
    CHECK(strstr(out,"enabled (request: 30 Hz)"),"explicit request retained");
    cv("cl_serverfps_adapt")->integer=0;cl_updaterate->integer=0;fx_ru=true;
}

static void test_toggle_notification_order(void)
{
    cvar_t *master = cv("cl_serverfps_adapt");
    const char *notice, *confirmed;
    connect_fresh(36, 1, 0); begin(); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60); accept(10);
    CL_ServerTiming_Frame();
    cls.realtime += 2500; CL_ServerTiming_Frame();
    out[0] = 0; nwire = 0; master->integer = 0; master->changed(master);
    CHECK(strstr(out, "Поддержка частоты сервера выше 10 Гц: выключена.") != NULL
          && cl.frametime.div == 6 && nwire == 3 && wire[1] == CLS_FPS && wire[2] == 10,
          "OFF reports local choice immediately while established rate stays 60: [%s]", out);
    CL_ServerTiming_Frame();
    CHECK(strstr(out, "Частота соединения: 10 Гц\n") == NULL, "no premature 10 Hz claim");
    setting(SVS_FPS, 10); CL_ServerTiming_Frame();
    notice = strstr(out, "Поддержка частоты сервера выше 10 Гц: выключена."); confirmed = strstr(out, "Частота соединения: 10 Гц\n");
    CHECK(notice && confirmed && notice < confirmed, "OFF notice precedes the confirmed 10 Hz mode: [%s]", out);
    out[0] = 0; master->integer = 1; master->changed(master);
    CHECK(strstr(out, "Поддержка частоты сервера выше 10 Гц: включена") != NULL && cl.frametime.div == 1,
          "ON reports local choice before negotiation: [%s]", out);
    CL_ServerTiming_Frame();
    CHECK(strstr(out, "Частота соединения: 60 Гц\n") == NULL, "no premature 60 Hz claim");
    setting(SVS_FPS, 60); CL_ServerTiming_Frame();
    notice = strstr(out, "Поддержка частоты сервера выше 10 Гц: включена"); confirmed = strstr(out, "Частота соединения: 60 Гц\n");
    CHECK(notice && confirmed && notice < confirmed, "ON notice precedes the confirmed 60 Hz mode: [%s]", out);
    out[0] = 0; CL_ServerTiming_Frame();
    CHECK(out[0] == 0, "no repeated toggle messages each frame");
    CL_ServerTiming_OnDisconnect(); cls.state = ca_disconnected; fx_ru = false;
    master->integer = 0; out[0] = 0; nwire = 0; master->changed(master);
    CHECK(strstr(out, "Support for server rates above 10 Hz: disabled.") != NULL && nwire == 0,
          "offline menu change is visible without a connection claim/request: [%s]", out);
    fx_ru = true;
}

static void test_core_clock(void)
{
    static const int rates[] = { 10, 20, 30, 40, 50, 60, 100 };
    for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        int R = rates[r];
        int64_t prev = 0;
        for (int64_t n = 1; n <= 60 * R; n++) {
            int64_t t = st_frame_time(n, R);
            int64_t step = t - prev;
            CHECK(step == 1000 / R || step == (1000 + R - 1) / R, "rate %d step %lld at %lld", R, (long long)step, (long long)n);
            if (n % R == 0) CHECK(t == n / R * 1000, "rate %d second %lld = %lld", R, (long long)(n / R), (long long)t);
            CHECK(st_frame_for_time(t, R) == n, "inverse rate %d n %lld", R, (long long)n);
            CHECK(st_frame_for_time(prev + 1, R) == n, "ceil inverse rate %d n %lld", R, (long long)n);
            prev = t;
        }
        CHECK(st_frame_time(10000000LL * R, R) == 10000000000LL, "long run rate %d", R);
        for (int64_t n = -3 * R; n < 0; n++) {
            int64_t t = st_frame_time(n, R);
            CHECK(t * R <= n * 1000 && (t + 1) * R > n * 1000, "negative floor rate %d n %lld", R, (long long)n);
            CHECK(st_frame_for_time(t, R) <= n && st_frame_time(st_frame_for_time(t, R), R) >= t, "negative inverse");
        }
    }
    int expect[] = { 16, 33, 50, 66, 83, 100 };
    for (int i = 0; i < 6; i++) CHECK(st_frame_time(i + 1, 60) == expect[i], "60 Hz first frames");
    CHECK(st_floor_div(-1, 60) == -1 && st_floor_div(-60, 60) == -1 && st_floor_div(59, 60) == 0, "floor div");

    /* the general clock and its verdicts */
    st_clock_t c, l;
    for (int n = 0; n < 5000; n++) {
        CHECK(st_frame_clock(n, 1, 100, true, &c) == ST_CLOCK_OK && st_frame_clock(n, 1, 100, false, &l) == ST_CLOCK_OK, "verdict");
        CHECK(c.servertime == l.servertime && c.prevservertime == l.prevservertime && c.keyservertime == l.keyservertime,
              "exact 10 Hz == legacy 10 Hz at %d", n);
    }
    CHECK(st_frame_clock(60, 6, 16, false, &l) == ST_CLOCK_OK && l.servertime == 960, "legacy 60 Hz drifts to 960 (upstream)");
    CHECK(st_frame_clock(60, 6, 16, true, &c) == ST_CLOCK_OK && c.servertime == 1000 && c.keyservertime == 1000, "exact 60 Hz = 1000");
    CHECK(st_frame_clock(61, 6, 16, true, &c) == ST_CLOCK_OK && c.prevservertime == 1000 && c.servertime == 1016
          && fabsf(c.inv - 1.0f / 16) < 1e-7f, "exact pair interval");
    CHECK(st_frame_clock(-1, 6, 16, true, &c) == ST_CLOCK_BACKWARDS, "backwards");
    CHECK(st_frame_clock(INT_MAX / 100 + 1, 1, 100, false, &c) == ST_CLOCK_OVERFLOW, "legacy overflow");
    CHECK(st_frame_clock(INT_MAX / 1000 * 60 + 600, 6, 16, true, &c) == ST_CLOCK_OVERFLOW, "exact overflow");
}

static void test_core_filters(void)
{
    const float alphas[] = { 0.7f, 0.15f, 0.1f, 0.8f, 0.05f };
    for (unsigned i = 0; i < 5; i++) {
        CHECK(st_alpha_per_sample(alphas[i], 1) == alphas[i], "alpha div1 identity");
        for (int div = 2; div <= 6; div++) {
            float a = st_alpha_per_sample(alphas[i], div), y10 = 0, y = 0;
            for (int k = 0; k < 10; k++) y10 += (1 - y10) * alphas[i];
            for (int k = 0; k < 10 * div; k++) y += (1 - y) * a;
            CHECK(fabsf(y - y10) < 1e-4f, "EWMA real-time response alpha %.2f div %d: %f vs %f", alphas[i], div, y, y10);
        }
    }
    CHECK(st_decay_per_sample(0.85f, 1) == 0.85f, "decay identity");
    CHECK(fabsf(powf(st_decay_per_sample(0.85f, 6), 6) - 0.85f) < 1e-6f, "decay per 100 ms");
    CHECK(st_lambda_for_dt(0.999, 100) == 0.999, "lambda identity");
    {
        double m = 1.0; int t = 0;
        for (int n = 1; n <= 600; n++) { int dt = (int)(st_frame_time(n, 60) - st_frame_time(n - 1, 60)); m *= st_lambda_for_dt(0.999, dt); t += dt; }
        CHECK(t == 10000 && fabs(m - pow(0.999, 100)) < 1e-9, "sway memory in seconds at 60 Hz");
    }
}

static void test_core_policy(void)
{
    st_request_t r;
    r = st_build_request(true, true, false, false, 0);  CHECK(r.send && !r.offer_exact && r.fps == 10, "OFF auto -> 10");
    r = st_build_request(true, true, false, false, 60); CHECK(r.send && !r.offer_exact && r.fps == 10, "OFF saved 60 -> 10");
    r = st_build_request(true, true, false, true, 0);   CHECK(r.send && r.offer_exact && r.fps == 0, "ON auto");
    r = st_build_request(true, true, false, true, 40);  CHECK(r.offer_exact && r.fps == 40, "ON 40");
    r = st_build_request(true, true, false, true, 100); CHECK(r.fps == 0, "invalid direct request safely becomes server maximum");
    r = st_build_request(false, true, false, true, 0);  CHECK(!r.send, "protocol 34/35 sends nothing");
    r = st_build_request(true, true, true, true, 0);    CHECK(!r.send, "playback sends nothing");
    r = st_build_request(true, false, false, true, 0);  CHECK(!r.send, "disconnected sends nothing");

    st_setting_ctx_t on = { false, true, 60 }, off = { false, false, 60 }, pb = { true, true, 60 };
    CHECK(st_classify_setting(0x4458, 1, &on) == ST_SETTING_EXACT_ACCEPT, "exact accept");
    CHECK(st_classify_setting(0x4458, 1, &off) == ST_SETTING_EXACT_REJECT, "exact not offered");
    CHECK(st_classify_setting(0x4458, 2, &on) == ST_SETTING_EXACT_REJECT, "exact value 2");
    CHECK(st_classify_setting(0x4458, 1, &pb) == ST_SETTING_PLAYBACK, "exact in playback");
    for (int v = 10; v <= 60; v += 10) CHECK(st_classify_setting(1, v, &on) == ST_SETTING_RATE_ACCEPT, "rate %d", v);
    const int bad[] = { 0, -10, 5, 15, 35, 59, 70, 100, 120 };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(st_classify_setting(1, bad[i], &on) == ST_SETTING_RATE_REJECT, "bad rate %d", bad[i]);
    CHECK(st_classify_setting(0, 1, &on) == ST_SETTING_UNKNOWN, "SVS_PLAYERUPDATES not ours");
    CHECK(st_classify_setting(1, 60, &pb) == ST_SETTING_PLAYBACK, "rate in playback");
}

/* ---- the engine glue -------------------------------------------------- */

static void test_requests(void)
{
    connect_fresh(36, 0, 60); begin();
    CHECK(nwire == 3 && wire[0] == clc_setting && wire[1] == CLS_FPS && wire[2] == 10 && flushes == 1,
          "OFF with saved 60 asks 10, no capability (n=%d)", nwire);
    CHECK(cl_updaterate->integer == 60, "saved cl_updaterate untouched");
    connect_fresh(35, 0, 0); begin(); CHECK(nwire == 0, "protocol 35 sends nothing");
    connect_fresh(34, 1, 0); begin(); CHECK(nwire == 0, "protocol 34 ON sends nothing");
    connect_fresh(36, 1, 0); begin();
    CHECK(nwire == 6 && wire[0] == clc_setting && wire[1] == CLS_EXACTFPS && wire[2] == 1
          && wire[3] == clc_setting && wire[4] == CLS_FPS && wire[5] == 0 && flushes == 1,
          "ON: capability strictly before CLS_FPS in one reliable message");
    nwire = 0; CL_ServerTiming_SendRequest(false); CHECK(nwire == 0, "unchanged request is not resent");
    fx_playback = true; connect_fresh(36, 1, 0); begin(); fx_playback = false;
    CHECK(nwire == 0, "demo/MVD playback sends nothing");
    cls.demo.playback = 1;
    accept(10);
    CHECK(!demo_resets,"no timer reset on normal playback");
    cls.demo.seeking = 1;
    accept(11);
    cls.demo.seeking = 0;
    accept(12);
    CHECK(demo_resets==1,"one reset per DM2 destination frame");
    cls.demo.playback = 0;
}

static void run_frames(int first, int count, int *last_time)
{
    for (int n = first; n < first + count; n++) {
        accept(n);
        CHECK(cl.servertime > *last_time || (n == first && *last_time < 0), "time moves forward at frame %d (%d <= %d)", n, cl.servertime, *last_time);
        CHECK(cl.prevservertime < cl.servertime, "prev before current");
        *last_time = cl.servertime;
    }
}

static void test_exact_peer_all_rates(void)
{
    static const int rates[] = { 10, 20, 30, 40, 50, 60 };
    for (int i = 0; i < 6; i++) {
        int R = rates[i], last = -1;
        connect_fresh(36, 1, 0); begin();
        setting(SVS_EXACTFPS, 1); setting(SVS_FPS, R);
        CHECK(cl.frametime_exact && cl.frametime.div == R / 10, "exact %d acknowledged", R);
        accept(5000);
        int t0 = cl.servertime;
        run_frames(5001, R * 5, &last);
        CHECK(cl.servertime - t0 == 5000, "rate %d: 5 s of frames = %d ms", R, cl.servertime - t0);
        {
            int fn = cl.frame.number - cl.serverdelta;
            CHECK(cl.servertime - cl.prevservertime == (int)(st_frame_time(fn, R) - st_frame_time(fn - 1, R)), "pair interval");
        }
        CHECK(cl.frames[cl.frame.number & UPDATE_MASK].servertime == cl.servertime
              && cl.frames[cl.frame.number & UPDATE_MASK].time_epoch == CL_ServerTiming_Epoch(), "frame stamp");
        if (R % 30 == 0) CHECK(fabsf(cl.frametime_inv - 1.0f / (cl.servertime - cl.prevservertime)) < 1e-9f, "inv from the pair");
    }
}

static void test_legacy_peer(void)
{
    int last = -1;
    /* ON, no answer at all: legacy 10 Hz */
    connect_fresh(36, 1, 0); begin(); accept(100); run_frames(101, 20, &last);
    CHECK(!cl.frametime_exact && cl.frametime.div == 1 && cl.servertime - cl.prevservertime == 100, "silent server stays 10 Hz");
    /* upstream server: SVS_FPS 60 without the capability -> legacy integer period (upstream) */
    connect_fresh(36, 1, 0); begin(); setting(SVS_FPS, 60); accept(600); last = -1;
    int t0 = cl.servertime; run_frames(601, 60, &last);
    CHECK(!cl.frametime_exact && cl.servertime - t0 == 960, "legacy 60 Hz keeps the upstream 16 ms period (%d)", cl.servertime - t0);
    /* GCD reduced: asked 40, the 60 Hz server answers 20 */
    connect_fresh(36, 1, 40); begin(); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 20);
    CHECK(cl.frametime_exact && cl.frametime.div == 2, "GCD-reduced answer is what is used");
}

static void test_rejections(void)
{
    connect_fresh(36, 1, 0); begin(); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60); accept(1000);
    int div = cl.frametime.div, sd = cl.serverdelta; nwire = 0; out[0] = 0;
    setting(SVS_FPS, 100);
    CHECK(cl.frametime.div == div && cl.serverdelta == sd, "100 Hz refused, clock kept (not clamped)");
    CHECK(nwire == 3 && wire[1] == CLS_FPS && wire[2] == 10, "one-shot 10 Hz fallback request");
    CHECK(strstr(out, "100") != NULL, "visible warning");
    nwire = 0; setting(SVS_FPS, 35); setting(SVS_FPS, 0); setting(SVS_FPS, -5);
    CHECK(nwire == 0 && cl.frametime.div == div, "fallback only once; other malformed rates refused");
    connect_fresh(36, 0, 0); begin(); setting(SVS_EXACTFPS, 1);
    CHECK(!cl.frametime_exact, "unsolicited capability ignored");
    connect_fresh(36, 1, 0); begin(); setting(SVS_EXACTFPS, 2);
    CHECK(!cl.frametime_exact, "capability value 2 ignored");
    setting(0x1234, 7); setting(0, 1);
    CHECK(!cl.frametime_exact && cl.frametime.div == 1, "unknown settings ignored");
    fx_playback = true; connect_fresh(36, 1, 0); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60); fx_playback = false;
    CHECK(!cl.frametime_exact && cl.frametime.div == 1, "playback never changes the clock");
}

static void test_transitions(void)
{
    int last = -1;
    connect_fresh(36, 1, 0); CL_ServerTiming_Subscribe(on_change); begin();
    setting(SVS_EXACTFPS, 1);
    CHECK(notes == 1 && !note_before.exact && note_after.exact && note_after.rate_hz == 10,
          "a clock-mode flip at the same rate is one real change (%d)", notes);
    setting(SVS_FPS, 10);
    CHECK(notes == 1, "the SVS_FPS of the same exchange is not another change");
    accept(777); run_frames(778, 30, &last);
    notes = 0;
    static const int seq[] = { 60, 20, 30, 60, 10, 60 };
    int number = cl.frame.number;
    for (int i = 0; i < 6; i++) {
        int before_time = cl.servertime;
        int before_rate = cl.frametime.div * 10;
        setting(SVS_FPS, seq[i]);
        CHECK(cl.serverdelta % cl.frametime.div == 0, "delta key-frame aligned after -> %d", seq[i]);
        int jump = (cl.frametime.div - (number + 1) % cl.frametime.div) % cl.frametime.div;  /* server SV_AlignKeyFrames */
        number += 1 + jump; accept(number);
        CHECK(cl.servertime > before_time, "%d -> %d Hz: time %d -> %d never backwards", before_rate, seq[i], before_time, cl.servertime);
        last = cl.servertime; run_frames(number + 1, seq[i], &last); number += seq[i];
    }
    CHECK(notes == 6, "one notification per real change (%d)", notes);
    int sd = cl.serverdelta; notes = 0;
    setting(SVS_FPS, 60); setting(SVS_FPS, 60); setting(SVS_EXACTFPS, 1);
    CHECK(notes == 0 && cl.serverdelta == sd, "duplicate acknowledgements change nothing");

    /* ON -> OFF: asks 10 only; the capability stays known; 10 Hz exact == 100 ms */
    nwire = 0; cv("cl_serverfps_adapt")->integer = 0; CL_ServerTiming_SendRequest(false);
    CHECK(nwire == 3 && wire[1] == CLS_FPS && wire[2] == 10, "ON->OFF asks 10 without the capability");
    setting(SVS_FPS, 10); accept(++number); last = cl.servertime; run_frames(number + 1, 10, &last); number += 10;
    CHECK(cl.frametime_exact && cl.servertime - cl.prevservertime == 100, "OFF: exact knowledge kept, intervals 100 ms");

    /* rapid ON/OFF/ON: answers applied in order, the last wins */
    notes = 0; nwire = 0;
    cv("cl_serverfps_adapt")->integer = 1; CL_ServerTiming_SendRequest(false);
    cv("cl_serverfps_adapt")->integer = 0; CL_ServerTiming_SendRequest(false);
    cv("cl_serverfps_adapt")->integer = 1; CL_ServerTiming_SendRequest(false);
    CHECK(nwire == 6 + 3 + 6, "three requests sent (%d words)", nwire);
    setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60); setting(SVS_FPS, 10); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60);
    accept(++number);
    CHECK(cl.frametime.div == 6 && notes == 3, "rapid toggles: final 60 Hz, 3 real changes (%d)", notes);

    /* serverdata starts a new time epoch: older stamps are not comparable */
    unsigned e = CL_ServerTiming_Epoch(); CL_ServerTiming_OnServerData(); CHECK(CL_ServerTiming_Epoch() == e + 1, "new epoch");
    CHECK(errors == 0, "no Com_Error on any transition");
}

static void test_summary(void)
{
    connect_fresh(36,1,0);begin();setting(SVS_EXACTFPS,1);setting(SVS_FPS,60);accept(10);
    status_sent=0;out[0]=0;CL_ServerTiming_Frame();
    CHECK(status_sent==1 && !out[0],"bounded discovery before first notice");
    cls.realtime+=2500;CL_ServerTiming_Frame();
    CHECK(!strcmp(out,"[1.2.3.4:27912] Частота соединения: 60 Гц\n"),"exact PO sample: [%s]",out);
    out[0]=0;CL_ServerTiming_PrintInfo(false);
    CHECK(strstr(out,"[1.2.3.4:27912] Connection rate: 60 Hz\n") && field(out,"Clock","exact-v1"),"protocol_info has the same headline and explicit diagnostics: [%s]",out);
    out[0]=0;CL_ServerTiming_Frame();CHECK(!out[0],"no per-frame duplicate");
    CL_ServerTiming_OnServerStatus(&cls.serverAddress,"\\sv_fps\\60");CL_ServerTiming_Frame();
    CHECK(!out[0],"late status metadata cannot repeat identical player notification");
    CL_ServerTiming_PrintInfo(false);CHECK(field(out,"sv_fps","60 Hz"),"status still accessible on explicit request");
    cls.realtime+=60000;cv("cl_serverfps_adapt")->integer=0;CL_ServerTiming_SendRequest(false);
    out[0]=0;CL_ServerTiming_Frame();cls.realtime+=500;CL_ServerTiming_Frame();CHECK(!out[0],"no premature downgrade");
    setting(SVS_FPS,10);CL_ServerTiming_Frame();
    CHECK(!strcmp(out,"[1.2.3.4:27912] Частота соединения: 10 Гц\n"),"acknowledged downgrade: [%s]",out);
    out[0]=0;CL_ServerTiming_PrintInfo(false);CHECK(field(out,"Confirmed rate","60 Hz"),"historical support retained in diagnostics only");
    cv("cl_serverfps_adapt")->integer=1;CL_ServerTiming_SendRequest(false);setting(SVS_FPS,60);out[0]=0;CL_ServerTiming_Frame();
    CHECK(strstr(out,"Частота соединения: 60 Гц\n"),"toggle back");
    setting(SVS_FPS,10);out[0]=0;CL_ServerTiming_Frame();CHECK(strstr(out,"Частота соединения: 10 Гц\n"),"actual rate change printed");
    connect_fresh(36,0,0);begin();setting(SVS_FPS,10);accept(10);netadr_t other={NA_IP,0x05060708,27915};
    CL_ServerTiming_OnServerStatus(&other,"\\sv_fps\\40");fx_ru=false;out[0]=0;CL_ServerTiming_Frame();cls.realtime+=2500;CL_ServerTiming_Frame();
    CHECK(!strcmp(out,"[1.2.3.4:27912] Connection rate: 10 Hz\n"),"EN10 simple notice: [%s]",out);
    out[0]=0;CL_ServerTiming_PrintInfo(false);CHECK(!field(out,"sv_fps","40 Hz"),"foreign status ignored");
    connect_fresh(36,1,0);begin();setting(SVS_EXACTFPS,1);setting(SVS_FPS,10);accept(10);
    out[0]=0;CL_ServerTiming_Frame();cls.realtime+=2500;CL_ServerTiming_Frame();
    CHECK(strstr(out,"Connection rate: 10 Hz\n"),"auto maximum answered10 stays numeric");
    cv("cl_serverfps_adapt")->integer=0;CL_ServerTiming_SendRequest(false);setting(SVS_FPS,10);out[0]=0;CL_ServerTiming_Frame();
    CHECK(!out[0],"same connection rate is not repeated on policy-only change");
    for(int mode=0;mode<3;mode++) {
        connect_fresh(mode==2?34:36,mode!=1,0);begin();accept(10);out[0]=0;CL_ServerTiming_Frame();cls.realtime+=2500;CL_ServerTiming_Frame();
        CHECK(!strcmp(out,"[1.2.3.4:27912] Connection rate: 10 Hz\n"),"no-answer ON/OFF/fixed protocol all use standard10: [%s]",out);
    }
    connect_fresh(36,0,0);begin();setting(SVS_FPS,10);accept(10);cls.realtime+=2500;CL_ServerTiming_Frame();out[0]=0;
    CL_ServerTiming_OnServerData();begin();setting(SVS_FPS,10);accept(20);cls.realtime+=2500;CL_ServerTiming_Frame();
    CHECK(!out[0],"same rate across map change stays quiet");
    setting(SVS_EXACTFPS,1);setting(SVS_FPS,60);CL_ServerTiming_OnServerData();begin();setting(SVS_FPS,10);accept(30);
    out[0]=0;CL_ServerTiming_PrintInfo(false);CHECK(!field(out,"Confirmed rate","60 Hz"),"new map resets historical support");
    fx_playback=true;out[0]=0;CL_ServerTiming_Frame();CHECK(!out[0],"no demo summary");fx_playback=false;fx_ru=true;
}

/* ---- Beta12.1 round 2 -------------------------------------------------- */

static void establish60(int *number)
{
    connect_fresh(36, 1, 0); begin(); setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 60);
    *number = 600; accept(*number);
    for (int i = 0; i < 60; i++) { cls.realtime += 16; accept(++*number); }
}

static void test_fallback_state(void)
{
    int number, e0, held, last;

    /* R2: an unsupported rate on an established 60 Hz stream holds the clock */
    establish60(&number);
    CL_ServerTiming_Frame(); cls.realtime += 2501; CL_ServerTiming_Frame();
    fx_ru = false; e0 = errors; nwire = 0; out[0] = 0; held = cl.servertime;
    setting(SVS_FPS, 100);
    CHECK(nwire == 3 && wire[1] == CLS_FPS && wire[2] == 10, "R2: one 10 Hz fallback request (%d words)", nwire);
    for (int i = 0; i < 60; i++) { cls.realtime += 10; accept(++number); }
    CHECK(cl.servertime == held, "R2: clock held while the rate is unsupported (%d -> %d)", held, cl.servertime);
    CHECK(!CL_ServerTiming_PairOnOneClock(), "R2: held frames are no velocity pair");
    setting(SVS_FPS, 0); setting(SVS_FPS, 35); setting(SVS_FPS, -5); setting(SVS_FPS, 100);
    CHECK(nwire == 3, "R2: repeated invalid settings send nothing more");
    {
        int warnings = 0; const char *p = out;
        while ((p = strstr(p, "100 Hz")) != NULL) { warnings++; p++; }
        CHECK(warnings == 1, "R2: one warning (%d)", warnings);
    }
    out[0] = 0; fx_ru = false; CL_ServerTiming_Frame();
    CHECK(strstr(out,"Connection rate not agreed") && strstr(out,"unsupported 100 Hz; 10 Hz requested"),"R2: explicit fallback: [%s]",out);
    out[0]=0;CL_ServerTiming_PrintInfo(false);
    CHECK(strstr(out,"unsupported 100 Hz") && field(out,"CLS_FPS","10"),"R2: effective request stays in diagnostics: [%s]",out);
    fx_ru = true;
    /* the fallback answer resumes a usable clock, time monotonic */
    setting(SVS_FPS, 10);
    last = cl.servertime;
    for (int i = 0; i < 20; i++) { cls.realtime += 100; accept(++number);
        CHECK(cl.servertime > last, "R2: resumed time moves forward"); last = cl.servertime; }
    CHECK(errors == e0 && cl.frametime.div == 1, "R2: resumed at 10 Hz without an error");
    /* a second invalid episode in the same map: no second request, bounded end */
    nwire = 0; setting(SVS_FPS, 120);
    CHECK(nwire == 0, "R2: the fallback request is sent once per map (%d words)", nwire);
    cls.realtime += 2500; accept(++number);
    CHECK(errors == e0 + 1, "R2: unanswered episode ends with exactly one error (%d)", errors - e0);
    CL_ServerTiming_OnDisconnect();          /* what the real ERR_DROP does next */

    /* resumed at the SAME rate: the first frame after the hold is not a pair */
    establish60(&number); e0 = errors;
    CHECK(CL_ServerTiming_PairOnOneClock(), "R4: consecutive frames on one clock are a pair");
    setting(SVS_FPS, 100); accept(++number); accept(++number);
    setting(SVS_FPS, 60); accept(++number);
    CHECK(!CL_ServerTiming_PairOnOneClock(), "R4: held -> resumed is no pair even at the same rate");
    accept(++number);
    CHECK(CL_ServerTiming_PairOnOneClock() && errors == e0, "R4: the next pair is valid again");
    CL_ServerTiming_OnDisconnect();

    /* timeout detected by the client frame when no frame arrives at all */
    establish60(&number); e0 = errors;
    setting(SVS_FPS, 100); cls.realtime += 2500; CL_ServerTiming_Frame();
    CHECK(errors == e0 + 1, "R2: timeout also without frames (%d)", errors - e0);
    CL_ServerTiming_Frame();
    CHECK(errors == e0 + 1, "R2: never a second error (%d)", errors - e0);
    CL_ServerTiming_OnDisconnect();
}

static void test_off_ignored(void)
{
    int number;

    /* R3: an established 60 Hz stream whose server ignores the OFF request */
    establish60(&number); fx_ru = false;
    CL_ServerTiming_Frame(); cls.realtime += 2501; CL_ServerTiming_Frame();
    cv("cl_serverfps_adapt")->integer = 0; CL_ServerTiming_SendRequest(false);
    cls.realtime += 2501; out[0] = 0; CL_ServerTiming_Frame();
    CHECK(strstr(out,"Connection rate: 60 Hz\n") && strstr(out,"did not confirm the change to 10 Hz"),"R3: ignored OFF cannot claim10: [%s]",out);
    out[0]=0;CL_ServerTiming_PrintInfo(false);
    CHECK(strstr(out,"Connection rate: 60 Hz\n") && strstr(out,"did not confirm the change to 10 Hz"),"R3: protocol_info agrees: [%s]",out);
    CHECK(cl.frametime.div == 6 && cl_updaterate->integer == 0, "R3: 60 Hz decoding and the saved preference kept");
    fx_ru = true;
    {
        st_summary_t s; char b[1024];
        memset(&s, 0, sizeof(s));
        s.rate_state = ST_RATE_NO_ANSWER; s.rate_hz = 60; s.exact = true; s.adapt = false; s.requested_fps = 10;
        st_format_summary(b, sizeof(b), &s, true);
        CHECK(strstr(b,"Частота соединения: 60 Гц\n") && strstr(b,"не подтвердил переход на 10 Гц"),"R3: RU actual rate and failed request: [%s]",b);
        s.rate_state=ST_RATE_FALLBACK;s.invalid_rate=100;st_format_summary(b,sizeof(b),&s,true);
        CHECK(strstr(b,"не согласована") && strstr(b,"неподдерживаемые 100 Гц; запрошено 10 Гц"),"R2: RU failure: [%s]",b);
    }
}

static void test_reorder(void)
{
    int number = 1000, last, n0;

    /* frames at the new 60 Hz numbering arrive before the (lost, resent)
     * SVS_FPS 60: decoded at the old 10 Hz clock until the setting arrives */
    connect_fresh(36, 1, 0); CL_ServerTiming_Subscribe(on_change); begin();
    setting(SVS_EXACTFPS, 1); setting(SVS_FPS, 10); accept(number);
    for (int i = 0; i < 10; i++) accept(++number);
    last = cl.servertime; notes = 0; n0 = errors;
    number += (6 - (number + 1) % 6) % 6;    /* server key-frame alignment */
    for (int i = 0; i < 12; i++) { accept(++number);
        CHECK(cl.servertime > last, "reorder A: monotonic before the setting"); last = cl.servertime; }
    setting(SVS_FPS, 60);
    for (int i = 0; i < 30; i++) { accept(++number);
        CHECK(cl.servertime > last, "reorder A: monotonic after the setting"); last = cl.servertime; }
    CHECK(notes == 1 && errors == n0, "reorder A: one notification, no error (%d)", notes);

    /* the reverse: 10 Hz numbering decoded at 60 Hz until SVS_FPS 10 arrives */
    notes = 0;
    for (int i = 0; i < 6; i++) { accept(++number);
        CHECK(cl.servertime > last, "reorder B: monotonic before the setting"); last = cl.servertime; }
    setting(SVS_FPS, 10);
    for (int i = 0; i < 10; i++) { accept(++number);
        CHECK(cl.servertime > last, "reorder B: monotonic after the setting"); last = cl.servertime; }
    CHECK(notes == 1 && errors == n0, "reorder B: one notification, no error (%d)", notes);
}

static void test_user_rate_and_command_floor(void)
{
    const char *bad[] = {"1", "5", "9", "11", "15", "59", "6e1", "61", "120", "1000", "-1", "", "abc", "2147483648", "0x3c", "60.0", "60junk"};
    int parsed = -1;
    CHECK(st_parse_updaterate("0", &parsed) && parsed == 0, "auto accepted");
    for (int rate=10; rate<=60; rate+=10) {
        char text[8]; snprintf(text, sizeof(text), "%d", rate);
        CHECK(st_parse_updaterate(text, &parsed) && parsed == rate, "supported rate accepted");
    }
    connect_fresh(PROTOCOL_VERSION_Q2PRO, 1, 60);
    cl_updaterate->string = "60"; CL_ServerTiming_UpdaterateChanged(cl_updaterate);
    for (unsigned i=0; i<sizeof(bad)/sizeof(bad[0]); i++) {
        CHECK(!st_parse_updaterate(bad[i], &parsed), "invalid syntax/rate rejected: %s", bad[i]);
        int f = flushes; cl_updaterate->string=bad[i]; cl_updaterate->integer=atoi(bad[i]);
        CL_ServerTiming_UpdaterateChanged(cl_updaterate);
        CHECK(cl_updaterate->integer == 60 && f == flushes, "bad value keeps preference without wire request: %s", bad[i]);
    }
    CHECK(st_command_packet_floor(false,60,100)==0, "send adaptation off");
    CHECK(st_command_packet_floor(true,10,100)==0, "legacy 10Hz untouched");
    CHECK(st_command_packet_floor(true,60,100)==100, "fixed commands keep 10ms send opportunities");
    CHECK(st_command_packet_floor(true,60,125)==125, "classic command schedule retained");
    CHECK(st_command_packet_floor(true,60,30)==60, "slow producer never fabricates commands");
    setting(SVS_EXACTFPS,1); setting(SVS_FPS,60); cls.state=ca_active;
    CHECK(CL_ServerTiming_CommandPacketFloor(100)==100, "acknowledged high-rate connection adapts");
    cv("cl_serverfps_send_adapt")->integer=0;
    CHECK(CL_ServerTiming_CommandPacketFloor(100)==0, "manual send override");
    cv("cl_serverfps_send_adapt")->integer=1; fx_playback=true;
    CHECK(CL_ServerTiming_CommandPacketFloor(100)==0, "demo does not adapt outgoing commands");
    fx_playback=false; cv("cl_serverfps_adapt")->integer=0;
    CHECK(CL_ServerTiming_CommandPacketFloor(100)==0, "master off immediately restores legacy pacing");
    cv("cl_serverfps_adapt")->integer=1; cls.netchan.protocol=34;
    CHECK(CL_ServerTiming_CommandPacketFloor(100)==0, "other protocol unchanged");
}

static void test_packet_cap_diagnostics(void)
{
    int number; establish60(&number);
    fx_packet_bypass = true; out[0] = 0; CL_ServerTiming_PrintInfo(false);
    CHECK(strstr(out, "fresh fixedmove commands bypass it") && !strstr(out, "Packet cap: saved / effective"), "packet cap bypass EN");
    out[0] = 0; CL_ServerTiming_PrintInfo(true);
    CHECK(strstr(out, "не ограничивает новые команды fixedmove"), "packet cap bypass RU");
    fx_packet_bypass = false; out[0] = 0; CL_ServerTiming_PrintInfo(false);
    CHECK(strstr(out, "Packet cap: saved / effective"), "normal working packet cap");
}

int main(void)
{
    cl_updaterate = Cvar_Get("cl_updaterate", "0", 0);
    CL_ServerTiming_Init();
    CHECK(cv("cl_serverfps_adapt")->integer == 0 && (cv("cl_serverfps_adapt")->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL))
          == (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL), "master: default 0, archived, global");
    CHECK(cv("cl_serverfps_debug")->flags == 0, "debug cvar is not archived");
    test_table_layout();
    test_auto_request_text();
    test_startup_policy();
    test_core_clock();
    test_core_filters();
    test_core_policy();
    test_requests();
    test_exact_peer_all_rates();
    test_legacy_peer();
    test_rejections();
    test_transitions();
    test_summary();
    test_toggle_notification_order();
    test_fallback_state();
    test_off_ignored();
    test_reorder();
    test_packet_cap_diagnostics();
    if (fails) { printf("server timing contract: %d failure(s)\n", fails); return 1; }
    printf("PASS: exact clock 10/20/30/40/50/60 + internal 100 Hz, legacy clock bit-for-bit\n");
    printf("PASS: requests (OFF 10 / ON capability first / 34-35 / playback), acknowledgements, rejections, fallback\n");
    printf("PASS: live transitions never move time backwards, one notification per real change, stamps/epochs\n");
    printf("PASS: per-connection summary RU/EN, bounded sv_fps discovery, filter real-time conversions\n");
    printf("PASS: loaded startup policy once; ON/OFF notification before server acknowledgement; offline changes visible\n");
    test_user_rate_and_command_floor();
    printf("PASS: round 2 - unsupported rate holds the clock and ends bounded; ignored OFF is not acknowledged; setting loss/reorder stays monotonic\n");
    return 0;
}
'''

# controlled RED: (file, needle, replacement, what must break)
RED = [
    ('server_timing_core.h', 'return a / b - (a % b < 0);', 'return a / b;', 'truncating floor'),
    ('server_timing_core.h', 'return -st_floor_div(-t * rate, 1000);', 'return st_floor_div(t * rate, 1000);', 'floor inverse'),
    ('server_timing_core.c', 'framenum = st_frame_for_time((int64_t)servertime + 1, rate);',
     'framenum = st_frame_for_time((int64_t)servertime, rate);', 'realign may repeat a time'),
    ('server_timing_core.c', 'return (int)(st_floor_div(delta, div) * div);', 'return (int)delta;', 'unaligned delta'),
    ('server_timing_core.c', '    if (!adapt)\n        return r;               /* legacy 10 Hz, no capability */\n',
     '', 'OFF honours the saved rate'),
    ('server_timing_core.c', '        if (value != ST_EXACT_CAPABILITY_V1 || !ctx->exact_offered)',
     '        if (value != ST_EXACT_CAPABILITY_V1)', 'unsolicited capability accepted'),
    ('server_timing_core.c', '    return rate >= ST_BASE_FRAMERATE && rate <= profile_max_rate &&',
     '    return rate >= ST_BASE_FRAMERATE &&', '100 Hz accepted on the wire'),
    ('server_timing_core.c', '    return 1.0f - powf(1.0f - alpha_10hz, 1.0f / (float)div);', '    return alpha_10hz;',
     'per-sample alpha at 60 Hz'),
    ('server_timing.c', '    if (r.offer_exact) {\n        MSG_WriteByte(clc_setting);\n        MSG_WriteShort(CLS_EXACTFPS);\n'
     '        MSG_WriteShort(ST_EXACT_CAPABILITY_V1);\n    }\n    MSG_WriteByte(clc_setting);\n    MSG_WriteShort(CLS_FPS);\n'
     '    MSG_WriteShort(r.fps);\n',
     '    MSG_WriteByte(clc_setting);\n    MSG_WriteShort(CLS_FPS);\n    MSG_WriteShort(r.fps);\n'
     '    if (r.offer_exact) {\n        MSG_WriteByte(clc_setting);\n        MSG_WriteShort(CLS_EXACTFPS);\n'
     '        MSG_WriteShort(ST_EXACT_CAPABILITY_V1);\n    }\n', 'capability after CLS_FPS'),
    ('server_timing.c', '    if (before->rate_hz == after->rate_hz && before->exact == after->exact)\n        return;\n', '',
     'duplicate acknowledgement notifies'),
    ('server_timing.c', '            st_send_fallback();\n', '', 'no controlled fallback'),
    ('server_timing.c', '    if (!NET_IsEqualAdr(from, &cls.serverAddress))\n        return;\n', '', 'foreign status sets sv_fps'),
    ('server_timing.c', '        if (!strcmp(line, previous)) {', '        if (false) {', 'summary every frame'),
    ('server_timing.c', '    } else if (cls.realtime - st.request_time < ST_WAIT_MS) {\n',
     '    } else if (cls.realtime - st.active_since < ST_WAIT_MS) {\n', 'live toggle not awaited'),
    ('server_timing.c', '    slot->time_epoch = st.time_epoch;\n', '', 'unstamped history'),
    ('server_timing.c', '            st_apply_rate_from(&before, cl.frametime.div * BASE_FRAMERATE);\n',
     '            st_apply_rate(cl.frametime.div * BASE_FRAMERATE);\n', 'clock-mode flip not notified'),
    ('server_timing.c', '        held = true;\n', '', 'R2: clock still advances on an unsupported rate'),
    ('server_timing.c', '    if (st.fallback_sent || cls.netchan.protocol', '    if (cls.netchan.protocol', 'R2: fallback request flood'),
    ('server_timing.c', '        if (cls.realtime - st.fallback_since >= ST_WAIT_MS) {\n            st_fallback_failed();\n            return;\n        }\n',
     '', 'R2: no error after the frame timeout'),
    ('server_timing.c', '    st.fallback_pending = false;     /* one error, never a loop */\n', '', 'R2: error loop'),
    ('server_timing.c', ' && r.rate_hz == BASE_FRAMERATE) {', ') {', 'R3: ignored OFF reported as acknowledged'),
    ('server_timing.c', '        st.clock_restart = held;     /* a held frame never starts a clock */\n',
     '        st.clock_restart = false;\n', 'R4: held frame counted as one clock'),
]


def build_and_run(src_dir: Path, work: Path, tag: str) -> tuple[int, str]:
    work.mkdir(parents=True, exist_ok=True)
    (work / 'server').mkdir(exist_ok=True)
    (work / 'client.h').write_text(STUB_CLIENT_H.replace('@FRAMETIME@', production_compute_frametime()), encoding='utf-8')
    (work / 'ping_adaptation.h').write_text(STUB_PA_H, encoding='utf-8')
    (work / 'server' / 'server.h').write_text(STUB_SERVER_H, encoding='utf-8')
    (work / 'harness.c').write_text(HARNESS, encoding='utf-8')
    for name in ('server_timing_core.c', 'server_timing_core.h', 'server_timing.c', 'server_timing.h'):
        if src_dir != work:
            shutil.copyfile(src_dir / name, work / name)
    exe = work / f'server_timing_{tag}.exe'
    cmd = [CC, '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-I', str(work),
           str(work / 'harness.c'), str(work / 'server_timing.c'), str(work / 'server_timing_core.c'), '-o', str(exe), '-lm']
    b = subprocess.run(cmd, capture_output=True, text=True, creationflags=NOWIN)
    if b.returncode:
        return 2, 'BUILD FAILED\n' + b.stdout + b.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding='utf-8', errors='replace',
                       creationflags=NOWIN, timeout=120)
    return r.returncode, r.stdout + r.stderr


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--red', action='store_true')
    args = ap.parse_args()
    protocol_values()
    prod = ROOT / 'src/client'
    code, text = build_and_run(prod, args.out / 'green', 'green')
    sys.stdout.write(text)
    if code:
        print(f'server timing contract: RED on production sources (exit {code})')
        return 1
    if not args.red:
        return 0
    failures = 0
    for i, (name, needle, repl, what) in enumerate(RED):
        work = args.out / f'red{i:02d}'
        work.mkdir(parents=True, exist_ok=True)
        for f in ('server_timing_core.c', 'server_timing_core.h', 'server_timing.c', 'server_timing.h'):
            shutil.copyfile(prod / f, work / f)
        target = work / name
        s = target.read_text(encoding='utf-8').replace('\r\n', '\n')
        if s.count(needle) != 1:
            print(f'RED {i:02d} {what}: mutation anchor not found exactly once')
            failures += 1
            continue
        target.write_text(s.replace(needle, repl), encoding='utf-8', newline='\n')
        c, t = build_and_run(work, work, f'red{i:02d}')
        ok = c != 0
        print(f'RED {i:02d} {"caught" if ok else "MISSED"}: {what}'
              + ('' if ok else '\n' + t[-400:]))
        failures += 0 if ok else 1
    code, _ = build_and_run(prod, args.out / 'green2', 'green2')
    print('GREEN restored on production sources' if code == 0 else 'GREEN NOT restored')
    if failures or code:
        return 1
    print(f'PASS: controlled RED {len(RED)}/{len(RED)} caught')
    return 0


if __name__ == '__main__':
    sys.exit(main())
