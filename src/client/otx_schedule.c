/*
Copyright (C) 2026 Q2PRO-X

When the OpenTDM-X updater may check by itself (see otx_schedule.h).
*/

#include "otx_schedule.h"

#include <stdio.h>

// Days since 1970-01-01 of a proleptic Gregorian date, and back
// (H. Hinnant's civil calendar algorithms): no time zone is involved.
static long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400;
    long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(long z, int *y, int *m, int *d)
{
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

int OTX_ScheduleMinutes(const char *hhmm, int def)
{
    int h, m;
    char tail;
    if (hhmm && sscanf(hhmm, "%d:%d%c", &h, &m, &tail) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60)
        return h * 60 + m;
    return def;
}

bool OTX_ScheduleInterval(const otx_schedule_t *s, const struct tm *now, char *key, size_t size, int *minutes_left)
{
    int cur = now->tm_hour * 60 + now->tm_min, y, m, d;
    long day = days_from_civil(now->tm_year + 1900, now->tm_mon + 1, now->tm_mday);
    bool in;

    if (s->start == s->end) {
        in = true;
        *minutes_left = 1440 - cur;
    } else if (s->start < s->end) {
        in = cur >= s->start && cur < s->end;
        *minutes_left = s->end - cur;
    } else {
        in = cur >= s->start || cur < s->end;
        *minutes_left = cur >= s->start ? 1440 - cur + s->end : s->end - cur;
        if (cur < s->end)
            day--;      // the overnight window belongs to the day it started
    }
    if (!in)
        return false;
    if (s->frequency == 1) {
        int monday0 = (int)(((day + 3) % 7 + 7) % 7);     // 1970-01-01 was a Thursday
        if (!(s->weekdays & (1 << monday0)))
            return false;
    } else if (s->frequency == 2) {
        int n = s->every_days < 1 ? 1 : s->every_days > 365 ? 365 : s->every_days;
        snprintf(key, size, "e%d-%ld", n, (day - (day % n + n) % n) / n);
        return true;
    }
    civil_from_days(day, &y, &m, &d);
    snprintf(key, size, "%04d-%02d-%02d", y, m, d);
    return true;
}

int OTX_ScheduleJitterSpan(int minutes_left)
{
    int span = minutes_left * 60 / 4;
    return span < 30 ? 30 : span > 900 ? 900 : span;
}
