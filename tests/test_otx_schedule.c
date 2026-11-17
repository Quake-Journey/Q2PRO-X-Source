/*
 * OpenTDM-X updater schedule (src/client/otx_schedule.c): which local times
 * are due for an automatic check, and which interval each belongs to.
 *
 * Usage: test_otx_schedule   (prints every failed case, exit 1 on failure)
 */

#include "../src/client/otx_schedule.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;

static void expect(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

// local time without any time zone: the module only reads the fields
static struct tm at(int y, int mo, int d, int h, int mi)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    return t;
}

static bool due(const otx_schedule_t *s, struct tm t, char *key, int *left)
{
    return OTX_ScheduleInterval(s, &t, key, 24, left);
}

int main(void)
{
    char key[24], key2[24];
    int left;
    otx_schedule_t daily = { .start = OTX_ScheduleMinutes("10:00", -1), .end = OTX_ScheduleMinutes("18:00", -1) };

    expect(OTX_ScheduleMinutes("10:00", -1) == 600 && OTX_ScheduleMinutes("18:30", -1) == 1110, "HH:MM parsed");
    expect(OTX_ScheduleMinutes("24:00", 7) == 7 && OTX_ScheduleMinutes("9:60", 7) == 7 &&
           OTX_ScheduleMinutes("", 7) == 7 && OTX_ScheduleMinutes("10:00x", 7) == 7 &&
           OTX_ScheduleMinutes(NULL, 7) == 7, "malformed HH:MM falls back");

    // default window 10:00-18:00, every day
    expect(!due(&daily, at(2026, 11, 2, 9, 59), key, &left), "09:59 is before the window");
    expect(due(&daily, at(2026, 11, 2, 10, 0), key, &left) && !strcmp(key, "2026-11-02") && left == 480,
           "10:00 opens the window (8 h left)");
    expect(due(&daily, at(2026, 11, 2, 17, 59), key, &left) && left == 1, "17:59 is inside, 1 min left");
    expect(!due(&daily, at(2026, 11, 2, 18, 0), key, &left), "18:00 closes the window");
    due(&daily, at(2026, 11, 2, 11, 0), key, &left);
    due(&daily, at(2026, 11, 3, 11, 0), key2, &left);
    expect(strcmp(key, key2) != 0, "each day is its own interval");

    // all day (start == end)
    otx_schedule_t all = { .start = 0, .end = 0 };
    expect(due(&all, at(2026, 11, 2, 0, 0), key, &left) && left == 1440 && due(&all, at(2026, 11, 2, 23, 59), key, &left),
           "start == end: the whole day");

    // overnight window 22:00-06:00 belongs to the day it started
    otx_schedule_t night = { .start = 22 * 60, .end = 6 * 60 };
    expect(due(&night, at(2026, 11, 2, 23, 0), key, &left) && !strcmp(key, "2026-11-02") && left == 420,
           "23:00 in an overnight window, 7 h left");
    expect(due(&night, at(2026, 11, 3, 5, 0), key2, &left) && !strcmp(key2, "2026-11-02") && left == 60,
           "05:00 next morning is the same interval");
    expect(!due(&night, at(2026, 11, 3, 12, 0), key, &left), "noon is outside the overnight window");
    expect(due(&night, at(2027, 1, 1, 1, 0), key, &left) && !strcmp(key, "2026-12-31"), "overnight across the year");
    expect(due(&night, at(2028, 3, 1, 1, 0), key, &left) && !strcmp(key, "2028-02-29"), "overnight back into Feb 29");

    // chosen weekdays: 2026-11-02 is a Monday
    otx_schedule_t weekdays = daily;
    weekdays.frequency = 1;
    weekdays.weekdays = 1 << 0 | 1 << 4;   // Monday and Friday
    expect(due(&weekdays, at(2026, 11, 2, 12, 0), key, &left), "Monday selected");
    expect(!due(&weekdays, at(2026, 11, 3, 12, 0), key, &left), "Tuesday not selected");
    expect(due(&weekdays, at(2026, 11, 6, 12, 0), key, &left), "Friday selected");
    expect(!due(&weekdays, at(2026, 11, 8, 12, 0), key, &left), "Sunday not selected");
    weekdays.weekdays = 1 << 6;
    expect(due(&weekdays, at(2026, 11, 8, 12, 0), key, &left) && !due(&weekdays, at(2026, 11, 9, 12, 0), key, &left),
           "Sunday only");
    weekdays.weekdays = 0;
    expect(!due(&weekdays, at(2026, 11, 2, 12, 0), key, &left), "no day selected: never due");
    otx_schedule_t night_mon = night;
    night_mon.frequency = 1;
    night_mon.weekdays = 1 << 0;
    expect(due(&night_mon, at(2026, 11, 3, 2, 0), key, &left), "Tuesday 02:00 belongs to Monday's overnight window");
    expect(!due(&night_mon, at(2026, 11, 2, 2, 0), key, &left), "Monday 02:00 belongs to Sunday's window");

    // every N days: one key per block of N local calendar days
    otx_schedule_t every3 = daily;
    every3.frequency = 2;
    every3.every_days = 3;
    int changes = 0;
    char prev[24] = "";
    for (int d = 1; d <= 30; d++) {
        expect(due(&every3, at(2026, 11, d, 12, 0), key, &left), "every 3 days: inside the window is due");
        if (strcmp(prev, key))
            changes++;
        strcpy(prev, key);
    }
    expect(changes >= 10 && changes <= 11, "every 3 days: about one new interval per 3 days");
    due(&every3, at(2026, 11, 2, 10, 0), key, &left);
    due(&every3, at(2026, 11, 2, 17, 59), key2, &left);
    expect(!strcmp(key, key2), "every 3 days: the same day keeps its interval");
    every3.every_days = 0;
    expect(due(&every3, at(2026, 11, 2, 12, 0), key, &left) && key[0] == 'e', "every 0 days clamps to 1");
    every3.every_days = 1;
    due(&every3, at(2026, 11, 2, 12, 0), key, &left);
    due(&every3, at(2026, 11, 3, 12, 0), key2, &left);
    expect(strcmp(key, key2) != 0, "every 1 day: daily intervals");

    // the first check in an interval waits a bounded random time
    expect(OTX_ScheduleJitterSpan(480) == 900 && OTX_ScheduleJitterSpan(1) == 30 && OTX_ScheduleJitterSpan(20) == 300,
           "jitter: quarter of the time left, 30 s .. 15 min");

    printf("OTX SCHEDULE: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
