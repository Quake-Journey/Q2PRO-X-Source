/*
 * Q2PRO-X demo playlist — shared runtime module for the modern
 * demo browser + modern demo player family (Patch 2 of the
 * follow-up branch).
 *
 * Scope:
 *   - owns the per-entry selection state the browser renders via
 *     its new checkbox column (Q1 = B: one module owns both
 *     selection and queue)
 *   - builds an ordered playback queue from that selection when
 *     "play all selected" fires (order = current visible browser
 *     order after active filter/sort)
 *   - advances through the queue automatically on playback end
 *   - quietly stops at end of queue (Q2 = (a))
 *   - allows mixed .dm2 / .mvd2 / packed entries (Q3 = both)
 *   - survives internal advance via an explicit "advancing" latch
 *     (Q6), so an external `demo` / `mvdplay` from the user
 *     correctly resets the playlist
 *
 * Runtime-only state. NOT persisted to the central demo index.
 * A rebuild / refresh of the index invalidates paths, so the
 * selection set is cleared; the queue (if already built) persists
 * while the user is watching.
 *
 * Player overlay is the canonical observer of playback-end
 * transitions (Q7 = DP_Draw edge) and the per-frame ticker for
 * the "did the last dispatched item actually start?" deadline
 * used by the failed-partial-skip path.
 */
#ifndef Q2PROX_DEMO_PLAYLIST_H
#define Q2PROX_DEMO_PLAYLIST_H

#include <stdbool.h>

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void PL_Init(void);
void PL_Shutdown(void);

/* ------------------------------------------------------------------ */
/* Selection set (browser-facing)                                      */
/* ------------------------------------------------------------------ */

/* Browser queries this to decide whether to render a ticked
 * checkbox for the given index-entry path. Case-insensitive path
 * match; NULL or empty strings always return false. */
bool  PL_IsSelected(const char *path);

/* Toggles the selection state for `path`. No-op on NULL/empty. */
void  PL_ToggleSelection(const char *path);

/* Clears the selection set entirely (called by the browser on
 * index rebuild/refresh, and after a successful build-from-
 * selection so the checkboxes reset to empty once the user has
 * started watching). */
void  PL_ClearSelection(void);

/* Number of currently-selected entries. Drives the browser's
 * enabled/disabled state for its "play selected (N)" button. */
int   PL_SelectedCount(void);

/* ------------------------------------------------------------------ */
/* Queue construction                                                  */
/* ------------------------------------------------------------------ */

/* Build the playback queue from the browser's current
 * filtered/sorted order. The browser walks its visible rows in
 * display order; for each row whose path is currently selected
 * it appends the path here. Starting item 0 fires immediately.
 *
 * Deep-copies the path bytes internally so the caller can
 * discard the strings right after. After this call returns
 * successfully the selection set is cleared (the user has
 * already "used" it) but the queue remains for navigation.
 *
 * No-op if `paths` is NULL or `count <= 0`. */
void  PL_BuildQueueFromOrderedPaths(const char *const *paths, int count);

/* ------------------------------------------------------------------ */
/* Queue state (player-facing + console commands)                      */
/* ------------------------------------------------------------------ */

bool        PL_IsActive(void);           /* a queue is loaded */
int         PL_Length(void);             /* total items in queue */
int         PL_Position(void);           /* 1-based current position, 0 if idle */
const char *PL_CurrentPath(void);        /* NULL if queue empty */
const char *PL_ItemPath(int index);      /* 0-based, NULL on out-of-range */

void  PL_Next(void);
void  PL_Prev(void);
void  PL_JumpTo(int index);              /* 0-based */
void  PL_Clear(void);                    /* console command path */

/* ------------------------------------------------------------------ */
/* Engine hooks                                                        */
/* ------------------------------------------------------------------ */

/* Called from the `demo` / `mvdplay` entry points AFTER the file
 * has been successfully opened (so we know a real playback is
 * about to begin). If the playlist module was expecting this
 * playback (because it just fired the command itself), the
 * "advancing" latch is cleared and the queue stays intact.
 * Otherwise the playlist treats this as an external / manual
 * playback and clears the queue so it doesn't surprise the user
 * with an auto-advance to a demo they didn't ask for. */
void  PL_NotifyPlaybackStarting(const char *path);

/* Called from DP_Draw on the mode != NONE -> mode == NONE
 * transition edge. If a queue is loaded and we have a next item,
 * advance to it. If we were on the last item, clear the queue.
 * Fires exactly once per transition — DP_Draw tracks the edge. */
void  PL_OnPlaybackEnded(void);

/* Called every frame from DP_Draw. Drives the "we dispatched a
 * demo command but playback never actually started" failure
 * path — after a deadline, we print an honest console line and
 * skip to the next item. */
void  PL_Tick(void);

#endif /* Q2PROX_DEMO_PLAYLIST_H */
