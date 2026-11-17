/* Cursor confinement is independent of relative gameplay input: fullscreen
 * menus/overlays still own the desktop area, but must retain a movable cursor.
 * Keep this small Win32 boundary shared by WGL/EGL and the API-fake tests. */
#pragma once

typedef struct {
    bool applied;
    RECT rect;
} win_cursor_clip_t;

static inline void Win_UpdateCursorClipState(win_cursor_clip_t *state, HWND wnd,
    bool active, bool fullscreen, bool grabbed, bool suspended, const RECT *client)
{
    RECT current, wanted = *client;
    bool want = wnd && active && !suspended && (fullscreen || grabbed) &&
        GetForegroundWindow() == wnd && !IsIconic(wnd);

    if (fullscreen) {
        /* Do not reach the shell's auto-hide taskbar activation pixels. The
         * inset affects only the cursor, never rendering or relative deltas. */
        wanted.left += 2; wanted.top += 2;
        wanted.right -= 2; wanted.bottom -= 2;
    }
    want = want && wanted.right > wanted.left && wanted.bottom > wanted.top;
    if (!want) {
        if (state->applied) {
            /* Another foreground app may already have taken the shared clip.
             * Release only the rectangle this window actually installed. */
            if (!GetClipCursor(&current)) return;
            if (EqualRect(&current, &state->rect) && !ClipCursor(NULL)) return;
            state->applied = false;
        }
        return;
    }

    /* Windows/display transitions can discard the clip without changing our
     * grab flag. Check the real state, and repair without recentering the mouse. */
    if (!state->applied || !GetClipCursor(&current) || !EqualRect(&current, &wanted)) {
        if (!ClipCursor(&wanted)) {
            return; /* retain the last owned rectangle; retry next event pump */
        }
    }
    state->rect = wanted;
    state->applied = true;
}
