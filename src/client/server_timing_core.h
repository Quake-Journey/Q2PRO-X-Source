/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * server_timing_core.h - Q2PRO-X 1.6 Beta 12.1, server snapshot clock.
 *
 * PURE core: no engine headers, no cvars, no netchan.  Everything that
 * decides a number lives here so tools/check_server_timing_*.py can compile
 * the production code against fixtures.  The engine glue is
 * src/client/server_timing.c.
 *
 * Three different quantities never mix in this file:
 *   - the server's own simulation rate (sv_fps), which a server may or may not
 *     report;
 *   - the snapshot rate THIS client was acknowledged (SVS_FPS);
 *   - the clock mode used to turn snapshot numbers into milliseconds:
 *     legacy (n * integer period, upstream Q2PRO) or exact
 *     (floor(n * 1000 / rate), the DosZone exact-v1 contract).
 * Rendering FPS and command/physics rates are not represented at all.
 */

#ifndef SERVER_TIMING_CORE_H
#define SERVER_TIMING_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ST_BASE_FRAMERATE   10      /* == BASE_FRAMERATE */
#define ST_BASE_FRAMETIME   100     /* == BASE_FRAMETIME (ms) */

/* DosZone exact-v1 wire contract (q2pro-60hz-client.md section 2).  The
 * capability index is outside the clientSetting_t/serverSetting_t enums on
 * purpose; value 1 promises at most 60 Hz (MAX_FRAMEDIV 6).  A future server
 * contract adds a NEW profile here; the clock below is already general. */
#define ST_SETTING_EXACTFPS     0x4458
#define ST_EXACT_CAPABILITY_V1  1
#define ST_PROFILE_V1_MAX_RATE  60

/* SVS_FPS index of serverSetting_t (R1Q2: SVS_PLAYERUPDATES = 0, SVS_FPS = 1).
 * The glue asserts that this matches protocol.h. */
#define ST_SVS_FPS_INDEX        1

/* ---------------------------------------------------------------------
 * exact arithmetic (64-bit; correct floor for negative operands)
 * --------------------------------------------------------------------- */

/* floor(a / b) for b > 0. */
static inline int64_t st_floor_div(int64_t a, int64_t b)
{
    return a / b - (a % b < 0);
}

/* Time of snapshot n at `rate` Hz: floor(n * 1000 / rate). */
static inline int64_t st_frame_time(int64_t n, int rate)
{
    return st_floor_div(n * 1000, rate);
}

/* First snapshot whose time is >= t: ceil(t * rate / 1000).  Must round UP:
 * floor would map T(1) = 16 ms at 60 Hz back to snapshot 0. */
static inline int64_t st_frame_for_time(int64_t t, int rate)
{
    return -st_floor_div(-t * rate, 1000);
}

/* ---------------------------------------------------------------------
 * per-frame clock
 * --------------------------------------------------------------------- */

typedef struct {
    int     servertime;         /* time of this snapshot (ms) */
    int     prevservertime;     /* previous nominal snapshot boundary (ms) */
    int     keyservertime;      /* 10 Hz key clock (ms, multiple of 100) */
    float   inv;                /* 1 / (servertime - prevservertime); exact only */
} st_clock_t;

typedef enum {
    ST_CLOCK_OK = 0,
    ST_CLOCK_BACKWARDS,         /* framenum < 0 */
    ST_CLOCK_OVERFLOW           /* time does not fit in int */
} st_clock_verdict_t;

/* framenum = snapshot number minus serverdelta.  `legacy_period` is the
 * integer period of the legacy clock (frametime.time), `div` the snapshots
 * per 10 Hz key frame. */
st_clock_verdict_t st_frame_clock(int framenum, int div, int legacy_period,
                                  bool exact, st_clock_t *out);

/* serverdelta after a rate/clock change while active, chosen so the NEXT
 * snapshot (number + 1) lands strictly after the current servertime and the
 * delta stays a multiple of div (key frames).  Contract section 3.6. */
int st_realign_exact(int frame_number, int servertime, int div);
/* Upstream Q2PRO formula, unchanged. */
int st_realign_legacy(int frame_number, int servertime, int legacy_period, int div);

/* ---------------------------------------------------------------------
 * negotiation
 * --------------------------------------------------------------------- */

typedef struct {
    bool    send;               /* write anything at all */
    bool    offer_exact;        /* CLS_EXACTFPS 1 first */
    int     fps;                /* CLS_FPS value */
} st_request_t;

/* Master OFF requests the legacy 10 Hz and never offers the capability,
 * whatever the saved cl_updaterate says.  Master ON offers exact-v1 and
 * requests the saved preference (0 = the server's maximum). */
st_request_t st_build_request(bool protocol_q2pro, bool connected, bool playback,
                              bool adapt, int updaterate);

/* Strict user input; reject partial numbers, overflows and rates outside v1. */
bool st_parse_updaterate(const char *text, int *rate);

/* Outgoing pacing only: never creates or changes a movement command. */
int st_command_packet_floor(bool enabled, int snapshot_rate, int command_rate);

typedef enum {
    ST_SETTING_UNKNOWN = 0,     /* not ours: ignore silently */
    ST_SETTING_EXACT_ACCEPT,    /* switch to the exact clock */
    ST_SETTING_EXACT_REJECT,    /* known index, unusable value or not offered */
    ST_SETTING_RATE_ACCEPT,     /* apply the snapshot rate */
    ST_SETTING_RATE_REJECT,     /* malformed / outside the transport profile */
    ST_SETTING_PLAYBACK         /* demo playback: never changes the clock */
} st_setting_verdict_t;

typedef struct {
    bool    playback;
    bool    exact_offered;      /* this map/connection offered CLS_EXACTFPS 1 */
    int     profile_max_rate;   /* ST_PROFILE_V1_MAX_RATE */
} st_setting_ctx_t;

st_setting_verdict_t st_classify_setting(int index, int value,
                                         const st_setting_ctx_t *ctx);

/* A snapshot rate the client can represent: a positive multiple of 10 up to
 * the profile maximum.  Anything else is refused, never clamped. */
bool st_rate_supported(int rate, int profile_max_rate);

/* ---------------------------------------------------------------------
 * equal real-time filter constants
 * --------------------------------------------------------------------- */

/* A per-sample EWMA weight tuned for 10 Hz samples, converted so `div`
 * samples per 100 ms give the same real-time response.  div <= 1 returns the
 * input bit-for-bit. */
float st_alpha_per_sample(float alpha_10hz, int div);
/* A per-sample multiplicative decay, same conversion. */
float st_decay_per_sample(float decay_10hz, int div);
/* A per-100-ms forgetting factor applied over dt milliseconds. dt == 100
 * returns the input bit-for-bit. */
double st_lambda_for_dt(double lambda_100ms, int dt_ms);

/* ---------------------------------------------------------------------
 * connection summary
 * --------------------------------------------------------------------- */

typedef enum {
    ST_RATE_ACKED = 0,          /* server acknowledged a snapshot rate */
    ST_RATE_PENDING,            /* request sent, no answer yet (within the wait) */
    ST_RATE_NO_ANSWER,          /* request sent, no answer within the wait */
    ST_RATE_NO_NEGOTIATION,     /* protocol 34/35: fixed 10 Hz */
    ST_RATE_FALLBACK            /* unsupported rate announced; 10 Hz requested, clock held */
} st_rate_state_t;

typedef enum {
    ST_SVFPS_UNKNOWN = 0,
    ST_SVFPS_STATUS,            /* status reply of this exact server/connection */
    ST_SVFPS_LOCAL              /* our own built-in server */
} st_svfps_source_t;

typedef struct {
    int                 sv_fps;         /* valid when source != UNKNOWN */
    st_svfps_source_t   sv_fps_source;
    st_rate_state_t     rate_state;
    int                 rate_hz;        /* acknowledged (or 10) */
    int                 confirmed_rate_hz; /* highest accepted rate on this map; not sv_fps */
    bool                exact;
    bool                adapt;
    int                 requested_fps;  /* CLS_FPS sent; 0 = server maximum */
    int                 invalid_rate;   /* ST_RATE_FALLBACK: what the server announced */
} st_summary_t;

/* Aligned UTF-8 fields for explicitly requested protocol_info diagnostics. */
size_t st_format_field(char *buf, size_t size, const char *label, const char *value);
/* Plain player notifications; one line except a pending/failed rate change. */
size_t st_format_policy(char *buf, size_t size, bool adapt, int request, bool ru);
size_t st_format_summary(char *buf, size_t size, const st_summary_t *s, bool ru);

#endif /* SERVER_TIMING_CORE_H */
