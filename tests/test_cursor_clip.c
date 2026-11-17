/* Exercise the production Win32 cursor boundary with deterministic OS state.
 * No desktop cursor/focus is touched by these fault/lifecycle scenarios. */
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include <stddef.h>
typedef struct { long left, top, right, bottom; } RECT;
typedef void *HWND;
static HWND foreground = (HWND)1;
static bool minimized, fail_set, fail_get;
static RECT desktop = {-1920, 0, 5160, 2160}, clip;
static int writes, releases;
static HWND GetForegroundWindow(void) { return foreground; }
static bool IsIconic(HWND w) { return minimized; }
static bool EqualRect(const RECT *a, const RECT *b)
{ return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom; }
static bool GetClipCursor(RECT *r) { *r = clip; return !fail_get; }
static bool ClipCursor(const RECT *r)
{
    if (fail_set) return false;
    if (r) { clip = *r; writes++; }
    else { clip = desktop; releases++; }
    return true;
}
#include "../src/windows/cursor_clip.h"

int main(void)
{
    win_cursor_clip_t state = {0};
    RECT full = {0, 0, 5160, 2160}, safe = {2, 2, 5158, 2158};
    RECT window = {-1600, 100, -320, 1000};
    clip = desktop;
#define UPDATE(active, fs, grab, suspended, rect) \
    Win_UpdateCursorClipState(&state, (HWND)1, active, fs, grab, suspended, rect)
    UPDATE(true, true, false, false, &full);  /* fullscreen menu */
    assert(state.applied && EqualRect(&clip, &safe) && writes == 1);
    for (int i = 0; i < 100; i++) UPDATE(true, true, i & 1, false, &full);
    assert(writes == 1); /* menu/game/overlay switches retain one restriction */
    clip = desktop; /* Windows/overlay cleared it; grab flag didn't change */
    UPDATE(true, true, true, false, &full);
    assert(EqualRect(&clip, &safe) && writes == 2);
    foreground = (HWND)2; /* actual foreground beats delayed activation event */
    UPDATE(true, true, true, false, &full);
    assert(!state.applied && EqualRect(&clip, &desktop) && releases == 1);
    UPDATE(true, true, true, false, &full); assert(releases == 1 && writes == 2);
    foreground = (HWND)1;
    UPDATE(true, true, false, false, &full); assert(state.applied);
    minimized = true;
    UPDATE(true, true, false, false, &full); assert(!state.applied);
    minimized = false;
    UPDATE(true, false, false, false, &window); assert(!state.applied);
    UPDATE(true, false, true, false, &window); assert(EqualRect(&clip, &window));
    UPDATE(true, false, false, false, &window); assert(EqualRect(&clip, &desktop));
    UPDATE(true, true, false, true, &full); assert(!state.applied); /* test window */
    fail_set = true;
    UPDATE(true, true, false, false, &full); assert(!state.applied);
    fail_set = false;
    UPDATE(true, true, false, false, &full); assert(EqualRect(&clip, &safe));
    fail_get = true;
    UPDATE(false, true, false, false, &full); assert(state.applied);
    fail_get = false; fail_set = true;
    UPDATE(false, true, false, false, &full); assert(state.applied);
    fail_set = false;
    UPDATE(false, true, false, false, &full); assert(!state.applied);
    UPDATE(true, true, false, false, &full);
    clip = window; foreground = (HWND)2; /* next app already owns its own clip */
    int prior_releases = releases;
    UPDATE(false, true, false, false, &full);
    assert(!state.applied && EqualRect(&clip, &window) && releases == prior_releases);
    foreground = (HWND)1;
    UPDATE(true, true, false, false, &window); /* negative monitor coordinates */
    assert(clip.left == -1598 && clip.right == -322 && clip.bottom == 998);
    RECT tiny = {0,0,2,2};
    UPDATE(true, true, false, false, &tiny); assert(!state.applied);
    UPDATE(true, true, false, false, &full);
    UPDATE(false, false, false, true, &full); /* shutdown */
    assert(!state.applied && EqualRect(&clip, &desktop));
    puts("Cursor confinement: PASS (fullscreen menu/game/overlays, repair, focus, windowed, negative monitor, failures, shutdown)");
}
