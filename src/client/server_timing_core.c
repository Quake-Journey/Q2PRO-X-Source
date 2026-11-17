/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * server_timing_core.c - pure decisions of the Beta 12.1 snapshot clock.
 * See server_timing_core.h.  No engine dependencies.
 */

#include "server_timing_core.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

st_clock_verdict_t st_frame_clock(int framenum, int div, int legacy_period,
                                  bool exact, st_clock_t *out)
{
    if (framenum < 0)
        return ST_CLOCK_BACKWARDS;
    if (div < 1)
        div = 1;

    if (exact) {
        int rate = div * ST_BASE_FRAMERATE;
        int64_t t = st_frame_time(framenum, rate);
        int64_t p = st_frame_time((int64_t)framenum - 1, rate);

        if (t > INT_MAX)
            return ST_CLOCK_OVERFLOW;
        out->servertime = (int)t;
        out->prevservertime = (int)p;
        out->inv = 1.0f / (float)(t - p);
    } else {
        if (legacy_period < 1)
            legacy_period = ST_BASE_FRAMETIME;
        if (framenum > INT_MAX / legacy_period)
            return ST_CLOCK_OVERFLOW;
        out->servertime = framenum * legacy_period;
        out->prevservertime = out->servertime - legacy_period;
        /* the legacy inverse is owned by the rate (upstream frametime_inv) */
        out->inv = div * (1.0f / ST_BASE_FRAMETIME);
    }
    out->keyservertime = (framenum / div) * ST_BASE_FRAMETIME;
    return ST_CLOCK_OK;
}

int st_realign_exact(int frame_number, int servertime, int div)
{
    int rate;
    int64_t framenum, delta;

    if (div < 1)
        div = 1;
    rate = div * ST_BASE_FRAMERATE;
    framenum = st_frame_for_time((int64_t)servertime + 1, rate);
    delta = (int64_t)frame_number + 1 - framenum;
    return (int)(st_floor_div(delta, div) * div);
}

int st_realign_legacy(int frame_number, int servertime, int legacy_period, int div)
{
    int delta, mod;

    if (legacy_period < 1)
        legacy_period = ST_BASE_FRAMETIME;
    if (div < 1)
        div = 1;
    delta = frame_number - servertime / legacy_period;
    mod = delta % div;          /* Q_align_down, upstream */
    return delta - mod;
}

st_request_t st_build_request(bool protocol_q2pro, bool connected, bool playback,
                              bool adapt, int updaterate)
{
    st_request_t r = { false, false, ST_BASE_FRAMERATE };

    if (!protocol_q2pro || !connected || playback)
        return r;

    r.send = true;
    if (!adapt)
        return r;               /* legacy 10 Hz, no capability */

    r.offer_exact = true;
    if (updaterate && !st_rate_supported(updaterate, ST_PROFILE_V1_MAX_RATE))
        updaterate = 0;
    r.fps = updaterate;         /* 0 = the server's maximum */
    return r;
}

bool st_rate_supported(int rate, int profile_max_rate)
{
    return rate >= ST_BASE_FRAMERATE && rate <= profile_max_rate &&
           rate % ST_BASE_FRAMERATE == 0;
}

bool st_parse_updaterate(const char *text, int *rate)
{
    unsigned value = 0;
    if (!text || !*text)
        return false;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > ST_PROFILE_V1_MAX_RATE)
            return false;
        value = value * 10u + (unsigned)(*text - '0');
    }
    if (value && !st_rate_supported((int)value, ST_PROFILE_V1_MAX_RATE))
        return false;
    *rate = (int)value;
    return true;
}

int st_command_packet_floor(bool enabled, int snapshot_rate, int command_rate)
{
    if (!enabled || snapshot_rate <= ST_BASE_FRAMERATE)
        return 0;
    return command_rate > snapshot_rate ? command_rate : snapshot_rate;
}

st_setting_verdict_t st_classify_setting(int index, int value,
                                         const st_setting_ctx_t *ctx)
{
    if (index == ST_SETTING_EXACTFPS) {
        if (ctx->playback)
            return ST_SETTING_PLAYBACK;
        if (value != ST_EXACT_CAPABILITY_V1 || !ctx->exact_offered)
            return ST_SETTING_EXACT_REJECT;
        return ST_SETTING_EXACT_ACCEPT;
    }
    if (index == ST_SVS_FPS_INDEX) {
        if (ctx->playback)
            return ST_SETTING_PLAYBACK;
        if (!st_rate_supported(value, ctx->profile_max_rate))
            return ST_SETTING_RATE_REJECT;
        return ST_SETTING_RATE_ACCEPT;
    }
    return ST_SETTING_UNKNOWN;
}

float st_alpha_per_sample(float alpha_10hz, int div)
{
    if (div <= 1)
        return alpha_10hz;
    return 1.0f - powf(1.0f - alpha_10hz, 1.0f / (float)div);
}

float st_decay_per_sample(float decay_10hz, int div)
{
    if (div <= 1)
        return decay_10hz;
    return powf(decay_10hz, 1.0f / (float)div);
}

double st_lambda_for_dt(double lambda_100ms, int dt_ms)
{
    if (dt_ms == ST_BASE_FRAMETIME)
        return lambda_100ms;
    if (dt_ms <= 0)
        return 1.0;
    return pow(lambda_100ms, (double)dt_ms / ST_BASE_FRAMETIME);
}

static size_t st_append(char *buf, size_t size, size_t len, const char *text)
{
    size_t n;

    if (len >= size)
        return len;
    n = strlen(text);
    if (n > size - 1 - len)
        n = size - 1 - len;
    memcpy(buf + len, text, n);
    len += n;
    buf[len] = 0;
    return len;
}

/* Labels are UTF-8: byte-count padding misaligns Russian console columns. */
size_t st_format_field(char *buf, size_t size, const char *label, const char *value)
{
    unsigned columns = 0;
    for (const unsigned char *p = (const unsigned char *)label; *p; p++)
        if ((*p & 0xc0) != 0x80) columns++;
    int padding = columns < 18 ? (int)(18 - columns) : 0;
    int n = snprintf(buf, size, "  %s%*s | %s\n", label, padding, "", value);
    return n > 0 && size ? ((size_t)n < size ? (size_t)n : size - 1) : 0;
}

/* Startup and menu changes announce the global preference, not a negotiated
 * connection. No ambiguous "adaptation" label and no duplicate request row. */
size_t st_format_policy(char *buf, size_t size, bool adapt, int request, bool ru)
{
    char value[128];
    if (!buf || !size) return 0;
    if (!adapt)
        snprintf(value, sizeof(value), "%s", ru ? "выключена" : "disabled");
    else if (request > 0)
        snprintf(value, sizeof(value), ru ? "включена (запрос: %d Гц)" : "enabled (request: %d Hz)", request);
    else
        snprintf(value, sizeof(value), ru ? "включена (авто, до %d Гц)" : "enabled (auto, up to %d Hz)", ST_PROFILE_V1_MAX_RATE);
    int n = snprintf(buf, size, ru ? "Поддержка частоты сервера выше 10 Гц: %s.\n"
                                  : "Support for server rates above 10 Hz: %s.\n", value);
    return n > 0 ? ((size_t)n < size ? (size_t)n : size - 1) : 0;
}

/* Ordinary notices contain the actual connection rate exactly once. An
 * extra explanation is needed only for pending/failed rate changes. */
size_t st_format_summary(char *buf, size_t size, const st_summary_t *s, bool ru)
{
    char text[256];
    size_t len = 0;
    if (!buf || !size) return 0;
    buf[0] = 0;
    if (s->rate_state == ST_RATE_FALLBACK) {
        len = st_append(buf, size, len, ru ? "Частота соединения не согласована.\n" : "Connection rate not agreed.\n");
        snprintf(text, sizeof(text), ru ? "  Сервер сообщил неподдерживаемые %d Гц; запрошено 10 Гц.\n"
                                       : "  Server reported unsupported %d Hz; 10 Hz requested.\n", s->invalid_rate);
        return st_append(buf, size, len, text);
    }
    snprintf(text, sizeof(text), ru ? "Частота соединения: %d Гц\n" : "Connection rate: %d Hz\n", s->rate_hz);
    len = st_append(buf, size, len, text);
    if (s->rate_state == ST_RATE_PENDING) {
        if (s->requested_fps > 0)
            snprintf(text, sizeof(text), ru ? "  Ожидается подтверждение перехода на %d Гц.\n" : "  Awaiting confirmation of %d Hz.\n", s->requested_fps);
        else
            snprintf(text, sizeof(text), "%s", ru ? "  Ожидается ответ сервера о смене частоты.\n" : "  Awaiting the server rate-change reply.\n");
        len = st_append(buf, size, len, text);
    } else if (s->rate_state == ST_RATE_NO_ANSWER &&
               (s->rate_hz != ST_BASE_FRAMERATE || s->confirmed_rate_hz > ST_BASE_FRAMERATE)) {
        if (s->requested_fps > 0)
            snprintf(text, sizeof(text), ru ? "  Сервер не подтвердил переход на %d Гц.\n" : "  Server did not confirm the change to %d Hz.\n", s->requested_fps);
        else
            snprintf(text, sizeof(text), "%s", ru ? "  Сервер не ответил на запрос смены частоты.\n" : "  Server did not answer the rate-change request.\n");
        len = st_append(buf, size, len, text);
    }
    return len;
}
