/*
 * Q2PRO-X demo playlist — Patch 2 of the demo family follow-up.
 * See demo_playlist.h for the public contract and the
 * pre-implementation decision log.
 *
 * Runtime-only state, dynamic arrays of owned paths. Not much
 * algorithmic work lives here — the module is mostly a
 * lifecycle + dispatcher that mediates between the browser
 * (selection UI) and the demo player (auto-advance observer).
 */

#include "client.h"
#include "demo_playlist.h"
#include "demo_index.h"

/* ------------------------------------------------------------------ */
/* Tuning                                                              */
/* ------------------------------------------------------------------ */

/* How long we wait after dispatching a `demo` / `mvdplay` command
 * before treating "playback never actually started" as a failure
 * and skipping to the next queue item. 1.5s is plenty for Cbuf to
 * flush and CL_PlayDemo_f / MVD_Play_f to wire up the playback
 * state, while still feeling responsive if the file simply
 * doesn't open. */
#define PL_ADVANCE_DEADLINE_MS 1500

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    char **items;
    int    count;
    int    capacity;
} pl_list_t;

/* Selection set populated by the browser as the user ticks
 * checkboxes. Order doesn't matter — the queue's own order comes
 * from the browser's visible filter/sort order at the moment of
 * "play all selected". */
static pl_list_t pl_selection;

/* Ordered playback queue. Populated by PL_BuildQueueFromOrderedPaths. */
static pl_list_t pl_queue;

/* 0-based cursor into pl_queue. -1 when the queue isn't active. */
static int  pl_cursor = -1;

/* Advancing latch — true while we're expecting CL_PlayDemo_f /
 * MVD_Play_f to confirm the playback we just dispatched. The
 * `deadline_ms` field is the `cls.realtime` moment at which we
 * give up and skip to the next item (failed-partial-skip path). */
static bool     pl_advancing;
static unsigned pl_advancing_deadline_ms;

/* ------------------------------------------------------------------ */
/* Tiny helpers                                                        */
/* ------------------------------------------------------------------ */

static char *pl_dup(const char *s)
{
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = Z_Malloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void pl_list_reserve(pl_list_t *list, int needed)
{
    if (needed <= list->capacity) return;
    int cap = list->capacity ? list->capacity : 16;
    while (cap < needed) cap *= 2;
    list->items = Z_Realloc(list->items, cap * sizeof(list->items[0]));
    list->capacity = cap;
}

static void pl_list_append(pl_list_t *list, const char *path)
{
    pl_list_reserve(list, list->count + 1);
    list->items[list->count++] = pl_dup(path);
}

static int pl_list_find(const pl_list_t *list, const char *path)
{
    if (!path || !*path) return -1;
    for (int i = 0; i < list->count; i++) {
        if (list->items[i] && !FS_pathcmp(list->items[i], path))
            return i;
    }
    return -1;
}

static void pl_list_remove(pl_list_t *list, int index)
{
    if (index < 0 || index >= list->count) return;
    Z_Free(list->items[index]);
    for (int i = index; i < list->count - 1; i++)
        list->items[i] = list->items[i + 1];
    list->count--;
}

static void pl_list_clear(pl_list_t *list)
{
    for (int i = 0; i < list->count; i++)
        Z_Free(list->items[i]);
    list->count = 0;
}

/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

/* Emit the correct engine command for the given demo path based
 * on its extension. `.dm2` / `.dm2.gz` go via the `demo` command;
 * `.mvd2` / `.mvd2.gz` go via `mvdplay --replace @@` so a single
 * MVD channel is reused rather than piling up per-item.
 *
 * The index stores full relpaths like `demos/foo.dm2`, but both
 * `demo` and `mvdplay` call `FS_EasyOpenFile` internally with a
 * `"demos/"` prefix of their own — passing an already-prefixed
 * path produced the `demos/demos/...` double-prefix bug seen in
 * the Patch 2 initial drop. Strip the leading `demos/` here so
 * each command gets the relative form it expects (mirrors what
 * the browser's single-play handler has always done). */
static void pl_dispatch_current(void)
{
    const char *path = PL_CurrentPath();
    if (!path || !path[0]) return;

    const char *p = path;
    if (!Q_strncasecmp(p, "demos/", 6))
        p += 6;

    di_type_t type = DI_TypeFromPath(path);

    /* Arm the advancing latch BEFORE emitting the command so that
     * the notification that fires from CL_PlayDemo_f / MVD_Play_f
     * sees the latch set and doesn't mistake us for an external
     * caller. */
    pl_advancing = true;
    pl_advancing_deadline_ms = cls.realtime + PL_ADVANCE_DEADLINE_MS;

    char buf[MAX_STRING_CHARS];
    if (type == DI_TYPE_MVD2) {
        Q_snprintf(buf, sizeof(buf),
                   "mvdplay --replace @@ \"%s\"\n", p);
    } else {
        /* .dm2 / .dm2.gz, or unknown — `demo` handles both. */
        Q_snprintf(buf, sizeof(buf), "demo \"%s\"\n", p);
    }
    Cbuf_AddText(&cmd_buffer, buf);
}

/* ------------------------------------------------------------------ */
/* Selection API                                                       */
/* ------------------------------------------------------------------ */

bool PL_IsSelected(const char *path)
{
    return pl_list_find(&pl_selection, path) >= 0;
}

void PL_ToggleSelection(const char *path)
{
    if (!path || !*path) return;
    int idx = pl_list_find(&pl_selection, path);
    if (idx >= 0)
        pl_list_remove(&pl_selection, idx);
    else
        pl_list_append(&pl_selection, path);
}

void PL_ClearSelection(void)
{
    pl_list_clear(&pl_selection);
}

int PL_SelectedCount(void)
{
    return pl_selection.count;
}

/* ------------------------------------------------------------------ */
/* Queue construction                                                  */
/* ------------------------------------------------------------------ */

void PL_BuildQueueFromOrderedPaths(const char *const *paths, int count)
{
    if (!paths || count <= 0) return;

    /* Taking over — drop any prior queue state. */
    pl_list_clear(&pl_queue);
    pl_cursor      = -1;
    pl_advancing   = false;

    /* Q2PRO-X 2026-04-28 demo metadata v2: skip paths that already
     * landed in the queue.  Required because the demo browser's
     * virtual-row tree views (By Map / By POV / By Mod) can list
     * the same physical demo under multiple top groups, and the
     * caller walks every visible row to preserve user-visible
     * order.  Without dedup the queue would replay the same demo
     * once per virtual appearance. */
    for (int i = 0; i < count; i++) {
        if (!paths[i] || !paths[i][0])
            continue;
        if (pl_list_find(&pl_queue, paths[i]) >= 0)
            continue;
        pl_list_append(&pl_queue, paths[i]);
    }
    if (pl_queue.count == 0) return;

    /* The user has spent the selection — clear the ticks now that
     * the queue has snapshotted their choice. The queue itself
     * persists for navigation. */
    PL_ClearSelection();

    pl_cursor = 0;
    Com_Printf("demo_playlist: started queue (%d item%s)\n",
               pl_queue.count, pl_queue.count == 1 ? "" : "s");
    pl_dispatch_current();
}

/* ------------------------------------------------------------------ */
/* Queue state                                                         */
/* ------------------------------------------------------------------ */

bool PL_IsActive(void)
{
    return pl_queue.count > 0 && pl_cursor >= 0;
}

int PL_Length(void)
{
    return pl_queue.count;
}

int PL_Position(void)
{
    return PL_IsActive() ? pl_cursor + 1 : 0;
}

const char *PL_CurrentPath(void)
{
    if (!PL_IsActive()) return NULL;
    return pl_queue.items[pl_cursor];
}

const char *PL_ItemPath(int index)
{
    if (index < 0 || index >= pl_queue.count) return NULL;
    return pl_queue.items[index];
}

void PL_Clear(void)
{
    pl_list_clear(&pl_queue);
    pl_cursor    = -1;
    pl_advancing = false;
}

void PL_Next(void)
{
    if (!PL_IsActive()) return;
    if (pl_cursor + 1 >= pl_queue.count) {
        /* Manual next at the last item is a no-op — the queue
         * stays active so the user's prev/list/next cluster
         * doesn't disappear out from under them. Natural playback
         * end still auto-clears on exhaustion via the
         * PL_OnPlaybackEnded path below, which is the Q2 = (a)
         * "stop quietly" contract. */
        return;
    }
    pl_cursor++;
    pl_dispatch_current();
}

void PL_Prev(void)
{
    if (!PL_IsActive()) return;
    if (pl_cursor <= 0) {
        /* Stay on item 0; prev at the head is a no-op rather
         * than wrapping around. Quieter UX for a non-loop queue. */
        return;
    }
    pl_cursor--;
    pl_dispatch_current();
}

void PL_JumpTo(int index)
{
    if (index < 0 || index >= pl_queue.count) return;
    pl_cursor = index;
    pl_dispatch_current();
}

/* ------------------------------------------------------------------ */
/* Engine hooks                                                        */
/* ------------------------------------------------------------------ */

void PL_NotifyPlaybackStarting(const char *path)
{
    if (pl_advancing) {
        /* We dispatched this playback ourselves — the advancing
         * latch was already armed. Clear it; the queue stays
         * intact. No need to cross-check the path against the
         * queue's current item: the Cbuf is FIFO and nothing
         * else could have slipped in between our dispatch and
         * this notification in the same user action. */
        (void)path;
        pl_advancing = false;
        return;
    }

    /* External playback — either the console `demo` / `mvdplay`
     * or an internal engine call we didn't originate. Per Q6,
     * this resets the playlist so the user isn't surprised by
     * an auto-advance to something they didn't pick. */
    if (PL_IsActive()) {
        Com_Printf("demo_playlist: external playback detected, "
                   "clearing queue\n");
    }
    PL_Clear();
}

void PL_OnPlaybackEnded(void)
{
    if (!PL_IsActive()) return;
    if (pl_advancing) {
        /* Playback-start notification hasn't landed yet. Don't
         * advance on a race where the engine briefly reports
         * "no demo" while Cbuf is mid-handoff; PL_Tick handles
         * the real "never started" deadline case. */
        return;
    }

    /* Natural end — advance (or stop if exhausted). */
    if (pl_cursor + 1 >= pl_queue.count) {
        Com_Printf("demo_playlist: end of queue\n");
        PL_Clear();
        return;
    }
    pl_cursor++;
    pl_dispatch_current();
}

void PL_Tick(void)
{
    /* Failed-partial-skip path. If we dispatched a command and
     * nothing has called PL_NotifyPlaybackStarting within the
     * deadline, the file couldn't be opened (typical cause: a
     * `DI_FLAG_PARTIAL` entry that looked playable at index
     * time but actually isn't). Print a clear console line and
     * skip to the next item. */
    if (!pl_advancing) return;
    if (!PL_IsActive())  return;
    if (cls.realtime < pl_advancing_deadline_ms) return;

    const char *failed = PL_CurrentPath();
    Com_WPrintf("demo_playlist: '%s' failed to start, "
                "advancing to next item.\n",
                failed ? failed : "?");
    pl_advancing = false;

    if (pl_cursor + 1 >= pl_queue.count) {
        Com_Printf("demo_playlist: end of queue\n");
        PL_Clear();
        return;
    }
    pl_cursor++;
    pl_dispatch_current();
}

/* ------------------------------------------------------------------ */
/* Console commands                                                    */
/* ------------------------------------------------------------------ */

static void PL_Clear_f(void)
{
    PL_Clear();
}

static void PL_Next_f(void)
{
    PL_Next();
}

static void PL_Prev_f(void)
{
    PL_Prev();
}

static const cmdreg_t pl_cmds[] = {
    { "demo_playlist_clear", PL_Clear_f },
    { "demo_playlist_next",  PL_Next_f  },
    { "demo_playlist_prev",  PL_Prev_f  },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Init / shutdown                                                     */
/* ------------------------------------------------------------------ */

void PL_Init(void)
{
    memset(&pl_selection, 0, sizeof(pl_selection));
    memset(&pl_queue,     0, sizeof(pl_queue));
    pl_cursor    = -1;
    pl_advancing = false;

    Cmd_Register(pl_cmds);
}

void PL_Shutdown(void)
{
    Cmd_Deregister(pl_cmds);
    pl_list_clear(&pl_selection);
    pl_list_clear(&pl_queue);
    Z_Free(pl_selection.items);
    Z_Free(pl_queue.items);
    memset(&pl_selection, 0, sizeof(pl_selection));
    memset(&pl_queue,     0, sizeof(pl_queue));
    pl_cursor    = -1;
    pl_advancing = false;
}
