/*
Copyright (C) 2026 Q2PRO-X

When the OpenTDM-X updater may check by itself (pure calendar logic, no I/O;
tests/test_otx_schedule.c).
*/

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

typedef struct {
    int start, end;         // local window, minutes after midnight; start == end: all day
    int frequency;          // 0 daily, 1 chosen weekdays, 2 every N days
    int weekdays;           // bit 0 = Monday ... bit 6 = Sunday
    int every_days;         // N for frequency 2
} otx_schedule_t;

// "HH:MM" -> minutes after midnight, or def when malformed.
int OTX_ScheduleMinutes(const char *hhmm, int def);

// False when no check is due at local time `now`. Otherwise `key` names the
// interval (one automatic check per key) and `minutes_left` is the time to
// the end of today's window. An overnight window belongs to the day it
// started; "every N days" counts local calendar days.
bool OTX_ScheduleInterval(const otx_schedule_t *s, const struct tm *now, char *key, size_t size, int *minutes_left);

// Random delay bound, in seconds, of the first check in an interval: a
// quarter of the time left in the window, 30 s to 15 min.
int OTX_ScheduleJitterSpan(int minutes_left);
