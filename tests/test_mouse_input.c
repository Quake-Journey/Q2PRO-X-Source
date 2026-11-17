/* Exercise the production mouse bookkeeping (src/windows/mouse_input.h) with
 * deterministic fake Win32 state: m_fixaccel apply/restore results, retries,
 * external changes, and legacy cursor recentring failures/geometry moves.
 * No real cursor, desktop or Windows setting is touched. */
#include <stdbool.h>
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

typedef int BOOL;
typedef unsigned int UINT;
typedef void *PVOID;
typedef void *HWND;
typedef struct { long x, y; } POINT;
typedef struct { long left, top, right, bottom; } RECT;
typedef void *HMONITOR;
typedef unsigned long DWORD;
#define FALSE 0
#define TRUE 1
#define SPI_GETMOUSE 3
#define SPI_SETMOUSE 4
#define MONITOR_DEFAULTTONULL 0

/* ---- fake system parameters ---- */
static int os_mouse[3];
static bool fail_get, fail_set, partial_set;
static int spi_gets, spi_sets;
static unsigned long last_error, next_error = 5;

static unsigned long GetLastError(void) { return last_error; }

static BOOL SystemParametersInfo(UINT action, UINT ui, PVOID pv, UINT flags)
{
    int *t = pv;
    (void)ui; (void)flags;
    if (action == SPI_GETMOUSE) {
        spi_gets++;
        if (fail_get) { last_error = next_error; return FALSE; }
        memcpy(t, os_mouse, sizeof(os_mouse));
        return TRUE;
    }
    assert(action == SPI_SETMOUSE);
    spi_sets++;
    if (fail_set) {
        if (partial_set) os_mouse[2] = t[2];  /* half-applied, then refused */
        last_error = next_error;
        return FALSE;
    }
    memcpy(os_mouse, t, sizeof(os_mouse));
    return TRUE;
}

/* ---- fake cursor and window ---- */
static POINT cursor;
static RECT client_origin = {100, 50, 1380, 770};   /* screen rect of the client area */
static RECT clip = {-100000, -100000, 100000, 100000};
static bool fail_setpos, fail_getpos, fail_c2s, fail_getclip;
static RECT gap;                    /* desktop area that no monitor covers */
static POINT gap_landing;           /* where Windows puts a cursor sent there */
static int setpos_calls;
static long motion_after_set, motion_due;  /* user motion before the readback */

static long clampl(long v, long lo, long hi) { return v < lo ? lo : v > hi - 1 ? hi - 1 : v; }

static BOOL SetCursorPos(int x, int y)
{
    setpos_calls++;
    if (fail_setpos) { last_error = 0; return FALSE; }
    cursor.x = clampl(x, clip.left, clip.right);
    cursor.y = clampl(y, clip.top, clip.bottom);
    if (cursor.x >= gap.left && cursor.x < gap.right && cursor.y >= gap.top && cursor.y < gap.bottom)
        cursor = gap_landing;
    motion_due = motion_after_set;
    motion_after_set = 0;
    return TRUE;
}
static BOOL GetCursorPos(POINT *p)
{
    if (fail_getpos) { last_error = 6; return FALSE; }
    cursor.x += motion_due;
    motion_due = 0;
    *p = cursor;
    return TRUE;
}
static HMONITOR MonitorFromPoint(POINT pt, DWORD flags)
{
    (void)flags;
    if (pt.x >= gap.left && pt.x < gap.right && pt.y >= gap.top && pt.y < gap.bottom)
        return NULL;
    return (HMONITOR)1;
}
static BOOL GetClipCursor(RECT *r)
{
    if (fail_getclip) { last_error = 5; return FALSE; }
    *r = clip;
    return TRUE;
}
static BOOL GetClientRect(HWND w, RECT *r)
{
    (void)w;
    r->left = r->top = 0;
    r->right = client_origin.right - client_origin.left;
    r->bottom = client_origin.bottom - client_origin.top;
    return TRUE;
}
static BOOL ClientToScreen(HWND w, POINT *p)
{
    (void)w;
    if (fail_c2s) { last_error = 1400; return FALSE; }
    p->x += client_origin.left;
    p->y += client_origin.top;
    return TRUE;
}

#include "../src/windows/mouse_input.h"

static void set_os(int a, int b, int c) { os_mouse[0] = a; os_mouse[1] = b; os_mouse[2] = c; }
static bool os_is(int a, int b, int c) { return os_mouse[0] == a && os_mouse[1] == b && os_mouse[2] == c; }

static void test_accel(unsigned base)
{
    win_mouse_accel_t st = {0};
    unsigned now = base;
    int i, w;

    /* Success: the user's triple is saved, {0,0,0} written, one write only. */
    set_os(6, 10, 1); spi_gets = spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    assert(os_is(0, 0, 0) && st.suppressed && st.saved_valid && spi_sets == 1);
    for (i = 0; i < 100; i++)  /* per-frame calls inside the verify window */
        assert(Win_MouseAccel_Update(&st, true, false, now + i) == WIN_ACCEL_EV_NONE);
    assert(spi_gets == 1 && spi_sets == 1);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED);
    assert(os_is(6, 10, 1) && !st.saved_valid && !st.suppressed);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_NONE && spi_sets == 2);

    /* Already off (also with non-zero thresholds): valid, nothing written. */
    set_os(0, 0, 0); spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_ALREADY_OFF);
    assert(spi_sets == 0 && !st.saved_valid && st.already_off);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_NONE && spi_sets == 0);
    set_os(6, 10, 0);
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_ALREADY_OFF && spi_sets == 0);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_NONE && os_is(6, 10, 0));

    /* Read failure: unknown, not success; no write, no obligation, bounded retry. */
    set_os(6, 10, 1); fail_get = true; spi_gets = spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_READ_FAILED);
    assert(!st.saved_valid && !st.suppressed && spi_sets == 0 && st.read_failures == 1);
    for (i = 1; i < WIN_MOUSE_ACCEL_RETRY_MS; i += 7)
        assert(Win_MouseAccel_Update(&st, true, false, now + i) == WIN_ACCEL_EV_NONE);
    assert(spi_gets == 1);
    fail_get = false;
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED && os_is(0, 0, 0));
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED && os_is(6, 10, 1));

    /* Refused write that still changed part of the state: obligation kept,
     * release gives the user's own triple back. */
    fail_set = partial_set = true; st.apply_failures = 0;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLY_FAILED);
    assert(os_is(6, 10, 0) && st.saved_valid && !st.suppressed && st.apply_failures == 1);
    fail_set = partial_set = false;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED);
    assert(os_is(6, 10, 1) && !st.saved_valid);

    /* Persistent refusal while playing: at most one write per retry interval. */
    fail_set = true; spi_sets = 0; w = 0;
    for (i = 0; i <= 10000; i += 4)  /* ten seconds of 250 fps frames */
        if (Win_MouseAccel_Update(&st, true, false, now + i) == WIN_ACCEL_EV_APPLY_FAILED) w++;
    assert(spi_sets == w && w == 11);
    fail_set = false;
    now += 10000;

    /* Failed restore, then retry: the obligation survives, no per-frame writes,
     * the next interval succeeds; `force` (shutdown) skips the wait. */
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED && os_is(0, 0, 0));
    fail_set = true; spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORE_FAILED);
    assert(st.saved_valid && os_is(0, 0, 0) && st.last_error == next_error);
    for (i = 1; i < WIN_MOUSE_ACCEL_RETRY_MS; i += 4)
        assert(Win_MouseAccel_Update(&st, false, false, now + i) == WIN_ACCEL_EV_NONE);
    assert(spi_sets == 1);
    assert(Win_MouseAccel_Update(&st, false, true, now + 5) == WIN_ACCEL_EV_RESTORE_FAILED && spi_sets == 2);
    fail_set = false;
    assert(Win_MouseAccel_Update(&st, false, false, now + 6) == WIN_ACCEL_EV_NONE);
    now += WIN_MOUSE_ACCEL_RETRY_MS + 5;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED);
    assert(os_is(6, 10, 1) && !st.saved_valid);
    /* A grab right after a failed restore must not re-save our own {0,0,0}. */
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORE_FAILED);
    fail_set = false;
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    assert(st.saved[0] == 6 && st.saved[1] == 10 && st.saved[2] == 1);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED && os_is(6, 10, 1));

    /* Another program re-enables acceleration during play: noticed only at
     * the verify interval, suppressed again, and ITS value is given back. */
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    set_os(4, 8, 2); spi_gets = 0;
    for (i = 1; i < WIN_MOUSE_ACCEL_VERIFY_MS; i += 4)
        assert(Win_MouseAccel_Update(&st, true, false, now + i) == WIN_ACCEL_EV_NONE);
    assert(spi_gets == 0);
    now += WIN_MOUSE_ACCEL_VERIFY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_REASSERTED);
    assert(os_is(0, 0, 0) && st.reasserts == 1 && st.saved[2] == 2);
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED && os_is(4, 8, 2));

    /* Same while it was already off: turned on externally -> suppressed, given back. */
    set_os(0, 0, 0);
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_ALREADY_OFF);
    set_os(6, 10, 1);
    now += WIN_MOUSE_ACCEL_VERIFY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_REASSERTED && os_is(0, 0, 0));
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED && os_is(6, 10, 1));
    /* A failed verify read is reported, retried later, and changes nothing. */
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_get = true; spi_sets = 0;
    now += WIN_MOUSE_ACCEL_VERIFY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_READ_FAILED);
    assert(st.suppressed && os_is(0, 0, 0) && spi_sets == 0);
    fail_get = false;
    assert(Win_MouseAccel_Update(&st, false, false, now + 1) == WIN_ACCEL_EV_RESTORED && os_is(6, 10, 1));

    /* Another program sets a newer value before the verify poll, then the
     * release comes: that value is kept, the older triple is not written. */
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    set_os(4, 8, 2); spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, false, false, now + 100) == WIN_ACCEL_EV_EXTERNAL_KEPT);
    assert(os_is(4, 8, 2) && spi_sets == 0 && !st.saved_valid && st.externals_kept == 1);

    /* Same during a background retry after a refused give-back. */
    set_os(6, 10, 1);
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now + 10) == WIN_ACCEL_EV_RESTORE_FAILED);
    fail_set = false;
    set_os(4, 8, 2); spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, false, false, now + 10 + WIN_MOUSE_ACCEL_RETRY_MS) ==
           WIN_ACCEL_EV_EXTERNAL_KEPT);
    assert(os_is(4, 8, 2) && spi_sets == 0 && !st.saved_valid && st.externals_kept == 2);

    /* A refused give-back that wrote part of the triple is still ours: the
     * retry writes the whole triple back. */
    set_os(6, 10, 1);
    now += WIN_MOUSE_ACCEL_RETRY_MS * 2;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_set = partial_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORE_FAILED);
    assert(os_is(0, 0, 1) && st.saved_valid);
    fail_set = partial_set = false;
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED && os_is(6, 10, 1));
    /* Someone else restored it meanwhile: done, nothing written. */
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORE_FAILED);
    fail_set = false;
    set_os(6, 10, 1); spi_sets = 0;
    now += WIN_MOUSE_ACCEL_RETRY_MS;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORED);
    assert(spi_sets == 0 && !st.saved_valid);

    /* Unreadable state at release: the obligation is kept and retried, no
     * blind write; at exit (force) the owed triple is the best guess. */
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_get = true; spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_READ_FAILED);
    assert(st.saved_valid && st.restore_wait && spi_sets == 0 && os_is(0, 0, 0));
    assert(Win_MouseAccel_Update(&st, false, false, now + 1) == WIN_ACCEL_EV_NONE);
    assert(Win_MouseAccel_Update(&st, false, false, now + WIN_MOUSE_ACCEL_RETRY_MS) ==
           WIN_ACCEL_EV_READ_FAILED && st.saved_valid && spi_sets == 0);
    assert(Win_MouseAccel_Update(&st, false, true, now + WIN_MOUSE_ACCEL_RETRY_MS + 1) ==
           WIN_ACCEL_EV_RESTORED);
    assert(os_is(6, 10, 1) && spi_sets == 1 && !st.saved_valid);
    fail_get = false;

    /* Back in play while a give-back is still pending: a newer value set
     * meanwhile becomes the one owed; one turned off by the user ends the duty. */
    now += WIN_MOUSE_ACCEL_RETRY_MS * 2;
    assert(Win_MouseAccel_Update(&st, true, false, now) == WIN_ACCEL_EV_APPLIED);
    fail_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now) == WIN_ACCEL_EV_RESTORE_FAILED);
    fail_set = false;
    set_os(4, 8, 2);
    assert(Win_MouseAccel_Update(&st, true, false, now + 1) == WIN_ACCEL_EV_REASSERTED);
    assert(os_is(0, 0, 0) && st.saved[0] == 4 && st.saved[2] == 2);
    assert(Win_MouseAccel_Update(&st, false, false, now + 2) == WIN_ACCEL_EV_RESTORED && os_is(4, 8, 2));
    set_os(6, 10, 1);
    assert(Win_MouseAccel_Update(&st, true, false, now + 3) == WIN_ACCEL_EV_APPLIED);
    fail_set = true;
    assert(Win_MouseAccel_Update(&st, false, false, now + 3) == WIN_ACCEL_EV_RESTORE_FAILED);
    fail_set = false;
    set_os(4, 8, 0); spi_sets = 0;
    assert(Win_MouseAccel_Update(&st, true, false, now + 4) == WIN_ACCEL_EV_ALREADY_OFF);
    assert(os_is(4, 8, 0) && spi_sets == 0 && !st.saved_valid && st.already_off);
    assert(Win_MouseAccel_Update(&st, false, false, now + 5) == WIN_ACCEL_EV_NONE && os_is(4, 8, 0));
}

static void test_legacy(void)
{
    win_mouse_legacy_t st = {0};
    POINT client;
    win_warp_result_t placed;
    int dx, dy, i;
    const long cx = 740, cy = 410;  /* screen centre of the 1280x720 client at 100,50 */

    cursor.x = cx; cursor.y = cy;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy && placed == WIN_WARP_NONE && client.x == 640 && client.y == 360);

    /* Ordinary movement: real delta, recentred, nothing repeated. */
    cursor.x += 10; cursor.y -= 5;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 10 && dy == -5 && placed == WIN_WARP_OK && cursor.x == cx && cursor.y == cy);
    setpos_calls = 0;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy && placed == WIN_WARP_NONE && setpos_calls == 0);

    /* Refused recentre: no fabricated repeat of the same offset. */
    fail_setpos = true;
    cursor.x += 20;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 20 && !dy && placed == WIN_WARP_FAILED && st.warp_failures == 1);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy && placed == WIN_WARP_NONE);
    cursor.x += 5;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 5 && placed == WIN_WARP_FAILED);
    fail_setpos = false;
    cursor.x -= 3;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == -3 && placed == WIN_WARP_OK && cursor.x == cx);

    /* Clamped by a clip that excludes the centre: the clip explains where it
     * landed, so it is measured from there and cannot spin. */
    clip.left = 800; clip.top = 0; clip.right = 1380; clip.bottom = 770;
    cursor.x = 900; cursor.y = cy;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 900 - cx && placed == WIN_WARP_CLIPPED && cursor.x == 800);
    assert(st.warp_clipped == 1 && st.last_anchor.x == 800 && !st.warp_moved && !st.warp_mismatches);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy);
    /* Movement during a clamped placement is still movement. */
    cursor.x = 850; motion_after_set = 3;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 50 && placed == WIN_WARP_MOVED && st.ref.x == 800);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 3 && placed == WIN_WARP_CLIPPED);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    clip.left = clip.top = -100000; clip.right = clip.bottom = 100000;
    cursor.x += 1;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 1 && placed == WIN_WARP_OK && cursor.x == cx);

    /* Movement between the recentre and its readback: the readback is a later
     * sample, so the +4 arrives on the next frame instead of being absorbed. */
    cursor.x += 10; motion_after_set = 4;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 10 && placed == WIN_WARP_MOVED && st.ref.x == cx && st.last_anchor.x == cx);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 4 && placed == WIN_WARP_OK && cursor.x == cx);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    assert(!st.warp_mismatches);
    /* Same with the clip unreadable: anchored on the target. */
    fail_getclip = true;
    cursor.x -= 6; motion_after_set = -2;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == -6 && placed == WIN_WARP_MOVED);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == -2 && placed == WIN_WARP_OK && cursor.x == cx);
    fail_getclip = false;

    /* The same movement during several recentres in a row (Codex round 2):
     * equal read-backs are ordinary motion, not confinement.  Every step
     * arrives exactly once, nothing counts as landed elsewhere, and the echo
     * filter's point stays the synthetic anchor. */
    for (i = 0; i < 2; i++) {
        const long step = i ? -3 : 4, first = i ? -9 : 10;
        long total = 0;
        int k;

        cursor.x += first; motion_after_set = step;
        assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
        total += dx;
        assert(dx == first && placed == WIN_WARP_MOVED);
        for (k = 0; k < 5; k++) {
            motion_after_set = step;
            assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
            total += dx;
            assert(dx == step && !dy && placed == WIN_WARP_MOVED);
            assert(st.last_anchor.x == cx && st.last_anchor.y == cy && st.ref.x == cx);
        }
        assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
        total += dx;
        assert(dx == step && placed == WIN_WARP_OK && cursor.x == cx);
        assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
        assert(total == first + 6 * step && !st.warp_mismatches);
    }

    /* Target on no monitor (a gap in the desktop): Windows puts the cursor
     * elsewhere, so the landing is measured from and never re-sent. */
    gap.left = cx - 50; gap.right = cx + 50; gap.top = cy - 50; gap.bottom = cy + 50;
    gap_landing.x = cx + 60; gap_landing.y = cy - 20;
    cursor.x = cx + 65; cursor.y = cy;  /* the user moved +65 from the centre */
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 65 && !dy && placed == WIN_WARP_MISPLACED && st.warp_mismatches == 1);
    assert(cursor.x == gap_landing.x && st.ref.x == gap_landing.x && st.ref.y == gap_landing.y);
    for (i = 0; i < 100; i++) {
        assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
        assert(!dx && !dy && placed == WIN_WARP_NONE);
    }
    cursor.x += 2;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 2 && !dy && placed == WIN_WARP_MISPLACED && st.ref.x == gap_landing.x);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    gap.left = gap.right = gap.top = gap.bottom = 0;
    cursor.x += 1;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 1 && placed == WIN_WARP_OK && cursor.x == cx && cursor.y == cy);

    /* Unreadable position after an accepted move: next frame re-bases. */
    cursor.x += 7;
    fail_getpos = false;
    {
        /* fail only the readback: move, then make GetCursorPos fail */
        POINT before = cursor;
        assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
        assert(dx == before.x - cx && placed == WIN_WARP_OK);
    }
    fail_getpos = true;
    assert(Win_MouseSetCursor(&st, cx, cy) == WIN_WARP_UNVERIFIED && !st.ref_valid);
    fail_getpos = false;
    cursor.x = cx + 4;  /* moved while unverified: treated as unknown, no delta */
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy);

    /* Unreadable cursor or geometry: no motion, reported. */
    fail_getpos = true;
    assert(!Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    fail_getpos = false; fail_c2s = true;
    assert(!Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    fail_c2s = false;

    /* Window moved without a recentre (geometry/DPI transition): the old
     * centre-relative reader saw the whole move as mouse motion. */
    SetCursorPos(cx, cy);
    st.ref_valid = false;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
    client_origin.left += 200; client_origin.right += 200;
    client_origin.top += 150; client_origin.bottom += 150;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(!dx && !dy && cursor.x == cx);
    cursor.x += 3;
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed));
    assert(dx == 3 && !dy && placed == WIN_WARP_OK && cursor.x == cx + 200 && cursor.y == cy + 150);
    assert(Win_MouseLegacyDelta(&st, (HWND)1, &dx, &dy, &client, &placed) && !dx && !dy);
}

int main(void)
{
    test_accel(1000);
    test_accel(UINT_MAX - 3000);  /* millisecond clock wraps during the run */
    test_legacy();
    puts("Mouse input: PASS (fixaccel apply/already-off/read+write failures/partial write/"
         "bounded retry/failed restore+retry/forced release/external change during play, "
         "before release, during a retry and before a re-grab; legacy recentre "
         "refused/clamped/movement before readback, repeated equal steps/target on no monitor/unverified, "
         "unreadable state, window moved)");
    return 0;
}
