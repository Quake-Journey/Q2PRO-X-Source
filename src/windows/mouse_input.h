/* Win32 mouse bookkeeping that must follow the real OS result, kept small and
 * free of engine headers so the API-fake test exercises the production code:
 *
 * - m_fixaccel (R1Q2 legacy cursor path): Windows pointer acceleration is
 *   suppressed only by a successful SPI_SETMOUSE, and the user's triple is
 *   given back only by a successful write.  Every give-back first reads what
 *   Windows holds: a newer setting from another program is kept, never
 *   overwritten.  Failed calls keep the obligation; retries and the
 *   external-change check are time-bounded, never per frame.
 * - Legacy cursor deltas are measured from where the recentre put the cursor:
 *   the target, clamped by the cursor clip as Windows does.  The readback is
 *   a later sample, so movement that arrives in between stays movement.  A
 *   refused recentre, or one whose target lies on no monitor (no landing
 *   point can be predicted), re-bases on the actual position, so it can never
 *   repeat the same offset as fabricated movement. */
#pragma once

/* The Windows calls whose result the bookkeeping follows.  client.c routes them
 * through swappable pointers for its in-game lifecycle fixture; the API-fake
 * test defines the functions themselves. */
#ifndef WIN_MOUSE_OS
#define WIN_MOUSE_OS(fn) fn
#endif

#define WIN_MOUSE_ACCEL_RETRY_MS    1000
#define WIN_MOUSE_ACCEL_VERIFY_MS   2000

typedef enum {
    WIN_ACCEL_EV_NONE,
    WIN_ACCEL_EV_APPLIED,       /* {0,0,0} written, user triple saved */
    WIN_ACCEL_EV_ALREADY_OFF,   /* acceleration already off: nothing written */
    WIN_ACCEL_EV_REASSERTED,    /* another program changed it; suppressed again */
    WIN_ACCEL_EV_READ_FAILED,   /* SPI_GETMOUSE failed: state unknown */
    WIN_ACCEL_EV_APPLY_FAILED,  /* SPI_SETMOUSE {0,0,0} failed */
    WIN_ACCEL_EV_RESTORED,      /* user triple written back (or already there) */
    WIN_ACCEL_EV_RESTORE_FAILED,/* write-back failed: obligation kept */
    WIN_ACCEL_EV_EXTERNAL_KEPT  /* give-back skipped: another program set a newer value */
} win_accel_event_t;

typedef struct {
    bool          saved_valid;  /* restoration obligation: write `saved` back */
    bool          suppressed;   /* our {0,0,0} write was accepted */
    bool          already_off;  /* acceleration was off: nothing written */
    bool          apply_wait;   /* a failed read/turn-off waits until apply_retry_at */
    bool          restore_wait; /* a failed give-back waits until restore_retry_at */
    bool          write_unknown;/* a refused write may have changed part of the triple */
    int           saved[3];
    unsigned      apply_retry_at;
    unsigned      restore_retry_at;
    unsigned      verify_at;
    unsigned      read_failures;
    unsigned      apply_failures;
    unsigned      restore_failures;
    unsigned      reasserts;
    unsigned      externals_kept;
    unsigned long last_error;   /* GetLastError() of the last failed call */
} win_mouse_accel_t;

static inline bool win_mouse_time_before_(unsigned now, unsigned when)
{
    return (int)(now - when) < 0;
}

static inline win_accel_event_t win_mouse_accel_fail_(win_mouse_accel_t *st,
    unsigned *counter, unsigned now, bool restoring, win_accel_event_t ev)
{
    (*counter)++;
    st->last_error = GetLastError();
    if (ev != WIN_ACCEL_EV_READ_FAILED)
        st->write_unknown = true;
    if (restoring) {
        st->restore_wait = true;
        st->restore_retry_at = now + WIN_MOUSE_ACCEL_RETRY_MS;
    } else {
        st->apply_wait = true;
        st->apply_retry_at = now + WIN_MOUSE_ACCEL_RETRY_MS;
    }
    return ev;
}

/* Whose value Windows holds while a give-back is owed: the owed triple
 * itself, our own {0,0,0} (after a refused write also any mix of 0 and the
 * owed values), or a newer setting another program made. */
typedef enum {
    WIN_ACCEL_OS_OWED,
    WIN_ACCEL_OS_OURS,
    WIN_ACCEL_OS_EXTERNAL
} win_accel_os_t;

static inline win_accel_os_t win_mouse_accel_whose_(const win_mouse_accel_t *st,
    const int cur[3])
{
    bool owed = true, ours = true;
    int i;

    for (i = 0; i < 3; i++) {
        owed = owed && cur[i] == st->saved[i];
        ours = ours && (cur[i] == 0 || (st->write_unknown && cur[i] == st->saved[i]));
    }
    return owed ? WIN_ACCEL_OS_OWED : ours ? WIN_ACCEL_OS_OURS : WIN_ACCEL_OS_EXTERNAL;
}

/* Reconcile the OS with `want`.  `force` skips the retry wait (shutdown). */
static inline win_accel_event_t Win_MouseAccel_Update(win_mouse_accel_t *st,
    bool want, bool force, unsigned now)
{
    int cur[3] = {0, 0, 0};
    static int zero[3] = {0, 0, 0};
    bool reassert = false;

    if (!want) {
        st->already_off = false;
        st->apply_wait = false;
        if (!st->saved_valid) {
            st->suppressed = false;
            st->restore_wait = false;
            return WIN_ACCEL_EV_NONE;
        }
        if (st->restore_wait && !force && win_mouse_time_before_(now, st->restore_retry_at))
            return WIN_ACCEL_EV_NONE;
        /* Releasing: no longer claimed as suppressed, whatever the result. */
        st->suppressed = false;
        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_GETMOUSE, 0, cur, 0)) {
            if (!force)
                return win_mouse_accel_fail_(st, &st->read_failures, now, true,
                                             WIN_ACCEL_EV_READ_FAILED);
            /* Exit with the state unknown: the owed triple is the best guess. */
            st->read_failures++;
            st->last_error = GetLastError();
        } else {
            switch (win_mouse_accel_whose_(st, cur)) {
            case WIN_ACCEL_OS_OWED:
                st->saved_valid = st->restore_wait = st->write_unknown = false;
                return WIN_ACCEL_EV_RESTORED;
            case WIN_ACCEL_OS_EXTERNAL:
                /* Newer than ours: the user's or their mouse software's choice. */
                memcpy(st->saved, cur, sizeof(st->saved));
                st->saved_valid = st->restore_wait = st->write_unknown = false;
                st->externals_kept++;
                return WIN_ACCEL_EV_EXTERNAL_KEPT;
            case WIN_ACCEL_OS_OURS:
                break;
            }
        }
        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, st->saved, 0))
            return win_mouse_accel_fail_(st, &st->restore_failures, now, true,
                                         WIN_ACCEL_EV_RESTORE_FAILED);
        st->saved_valid = st->restore_wait = st->write_unknown = false;
        return WIN_ACCEL_EV_RESTORED;
    }

    if (st->apply_wait && win_mouse_time_before_(now, st->apply_retry_at))
        return WIN_ACCEL_EV_NONE;

    if (st->suppressed || st->already_off) {
        /* Mouse utilities can re-apply their profile while we play. */
        if (win_mouse_time_before_(now, st->verify_at))
            return WIN_ACCEL_EV_NONE;
        st->verify_at = now + WIN_MOUSE_ACCEL_VERIFY_MS;
        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_GETMOUSE, 0, cur, 0))
            return win_mouse_accel_fail_(st, &st->read_failures, now, false,
                                         WIN_ACCEL_EV_READ_FAILED);
        st->apply_wait = false;
        if (st->already_off ? cur[2] == 0 :
            cur[0] == 0 && cur[1] == 0 && cur[2] == 0)
            return WIN_ACCEL_EV_NONE;
        /* The new value is what Windows would have without us: give that
         * back on release instead of the older one. */
        memcpy(st->saved, cur, sizeof(st->saved));
        st->saved_valid = true;
        st->suppressed = st->already_off = false;
        st->reasserts++;
        reassert = true;
    } else if (!st->saved_valid) {
        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_GETMOUSE, 0, cur, 0))
            return win_mouse_accel_fail_(st, &st->read_failures, now, false,
                                         WIN_ACCEL_EV_READ_FAILED);
        st->apply_wait = false;
        if (cur[2] == 0) {
            st->already_off = true;
            st->verify_at = now + WIN_MOUSE_ACCEL_VERIFY_MS;
            return WIN_ACCEL_EV_ALREADY_OFF;
        }
        memcpy(st->saved, cur, sizeof(st->saved));
        st->saved_valid = true;
    } else {
        /* A turn-off or a give-back is still pending: another program may
         * have set a newer value meanwhile, which then becomes the one owed. */
        if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_GETMOUSE, 0, cur, 0))
            return win_mouse_accel_fail_(st, &st->read_failures, now, false,
                                         WIN_ACCEL_EV_READ_FAILED);
        st->apply_wait = false;
        if (win_mouse_accel_whose_(st, cur) == WIN_ACCEL_OS_EXTERNAL) {
            if (cur[2] == 0) {
                /* They turned it off themselves: nothing to suppress or owe. */
                st->saved_valid = st->restore_wait = st->write_unknown = false;
                st->already_off = true;
                st->verify_at = now + WIN_MOUSE_ACCEL_VERIFY_MS;
                return WIN_ACCEL_EV_ALREADY_OFF;
            }
            memcpy(st->saved, cur, sizeof(st->saved));
            st->reasserts++;
            reassert = true;
        }
    }

    /* A rejected write may still have changed part of the state, so the
     * obligation stays and the next read accepts that mix as ours. */
    if (!WIN_MOUSE_OS(SystemParametersInfo)(SPI_SETMOUSE, 0, zero, 0))
        return win_mouse_accel_fail_(st, &st->apply_failures, now, false,
                                     WIN_ACCEL_EV_APPLY_FAILED);
    st->suppressed = true;
    st->apply_wait = st->restore_wait = st->write_unknown = false;
    st->verify_at = now + WIN_MOUSE_ACCEL_VERIFY_MS;
    return reassert ? WIN_ACCEL_EV_REASSERTED : WIN_ACCEL_EV_APPLIED;
}
typedef struct {
    bool          ref_valid;    /* `ref` is set: the next delta is measured from it */
    POINT         ref;          /* screen point the next delta is measured from */
    POINT         last_target;
    POINT         last_anchor;  /* where the placement put the cursor: the target
                                   clamped by the clip (the echo filter's point) */
    POINT         last_actual;
    unsigned      warps;
    unsigned      warp_failures;
    unsigned      warp_clipped;     /* target outside the clip: placed on its edge */
    unsigned      warp_moved;       /* read back off the anchor: kept as movement */
    unsigned      warp_mismatches;  /* target on no monitor: landed elsewhere */
    unsigned      read_failures;
    unsigned long last_error;
} win_mouse_legacy_t;

typedef enum {
    WIN_WARP_NONE,              /* no placement was needed */
    WIN_WARP_FAILED,
    WIN_WARP_OK,
    WIN_WARP_CLIPPED,           /* accepted; the clip put it on its edge */
    WIN_WARP_MOVED,             /* read back off the anchor: the rest is movement */
    WIN_WARP_MISPLACED,         /* target on no monitor: measured from the landing */
    WIN_WARP_UNVERIFIED         /* accepted, readback failed */
} win_warp_result_t;

/* The single synthetic cursor placement.  Windows puts the cursor on the
 * target clamped by the cursor clip; that anchor is what the next delta is
 * measured from.  The readback is a later sample, not part of the move:
 * movement that arrives in between stays in the next delta, however often
 * it repeats.  Only evidence that the anchor cannot be reached -- it lies on
 * no monitor, so Windows puts the cursor elsewhere -- makes the readback the
 * reference instead. */
static inline win_warp_result_t Win_MouseSetCursor(win_mouse_legacy_t *st, int x, int y)
{
    POINT actual, anchor;
    RECT clip;
    bool reachable;

    st->last_target.x = anchor.x = x;
    st->last_target.y = anchor.y = y;
    if (WIN_MOUSE_OS(GetClipCursor)(&clip) &&
        clip.right > clip.left && clip.bottom > clip.top) {
        if (anchor.x < clip.left)       anchor.x = clip.left;
        if (anchor.x > clip.right - 1)  anchor.x = clip.right - 1;
        if (anchor.y < clip.top)        anchor.y = clip.top;
        if (anchor.y > clip.bottom - 1) anchor.y = clip.bottom - 1;
    }
    st->last_anchor = anchor;
    reachable = WIN_MOUSE_OS(MonitorFromPoint)(anchor, MONITOR_DEFAULTTONULL) != NULL;
    if (!WIN_MOUSE_OS(SetCursorPos)(x, y)) {
        st->warp_failures++;
        st->last_error = GetLastError();
        return WIN_WARP_FAILED;
    }
    st->warps++;
    if (!WIN_MOUSE_OS(GetCursorPos)(&actual)) {
        st->read_failures++;
        st->last_error = GetLastError();
        st->ref_valid = false;  /* next poll re-bases without a delta */
        return WIN_WARP_UNVERIFIED;
    }
    st->last_actual = actual;
    st->ref_valid = true;
    if (actual.x != anchor.x || actual.y != anchor.y) {
        if (!reachable) {
            st->warp_mismatches++;
            st->ref = actual;
            return WIN_WARP_MISPLACED;
        }
        st->warp_moved++;
        st->ref = anchor;
        return WIN_WARP_MOVED;
    }
    st->ref = anchor;
    if (anchor.x != x || anchor.y != y) {
        st->warp_clipped++;
        return WIN_WARP_CLIPPED;
    }
    return WIN_WARP_OK;
}

/* Screen point of the client-area centre, from the window's current geometry. */
static inline bool Win_MouseClientCentre(HWND wnd, POINT *client, POINT *screen)
{
    RECT rc;

    if (!wnd || !GetClientRect(wnd, &rc) || rc.right <= 0 || rc.bottom <= 0)
        return false;
    client->x = (rc.right - rc.left) / 2;
    client->y = (rc.bottom - rc.top) / 2;
    *screen = *client;
    return ClientToScreen(wnd, screen);
}

/* R1Q2 legacy cursor delta: displacement from the reference, then a recentre
 * only after real movement.  Returns false (no motion) when the cursor or the
 * window geometry cannot be read; `*warped` reports an accepted recentre. */
static inline bool Win_MouseLegacyDelta(win_mouse_legacy_t *st, HWND wnd,
    int *dx, int *dy, POINT *centre_client, win_warp_result_t *warped)
{
    POINT cp, centre;

    *dx = *dy = 0;
    *warped = WIN_WARP_NONE;
    if (!WIN_MOUSE_OS(GetCursorPos)(&cp)) {
        st->read_failures++;
        st->last_error = GetLastError();
        return false;
    }
    if (!Win_MouseClientCentre(wnd, centre_client, &centre)) {
        st->read_failures++;
        st->last_error = GetLastError();
        return false;
    }
    if (!st->ref_valid) {
        st->ref = cp;
        st->ref_valid = true;
    }
    *dx = cp.x - st->ref.x;
    *dy = cp.y - st->ref.y;
    if (!*dx && !*dy)
        return true;
    if (cp.x == centre.x && cp.y == centre.y) {
        st->ref = cp;
        return true;
    }
    *warped = Win_MouseSetCursor(st, centre.x, centre.y);
    if (*warped == WIN_WARP_FAILED) {
        st->ref = cp;
    }
    return true;
}
