/*
 * Q2PRO-X Patch-3b Round-2: exact `next frag` MVD director backend.
 *
 * Approach: **pre-scan**. On demo start we read the whole `.mvd2`
 * file through a scratch MVD parser (see MVD_PreScanFrags in
 * src/server/mvd/client.c) and build the complete frag timeline
 * BEFORE playback begins. The director then commits POV switches
 * `lead_sec` seconds AHEAD of each wire event — which is only
 * possible when the future is already known. A live-observation
 * approach (watch once, then use on replay) was rejected as
 * self-learning noise; the user explicitly asked for full upfront
 * knowledge.
 *
 * Consumer-facing API (see mvd_nextfrag.h):
 *
 *   MVD_NextFrag_OnDemoStart(path)
 *     Triggers a pre-scan of the demo file. Rebuilds the in-
 *     memory timeline from scratch whenever the path changes;
 *     same-path reopen reuses the existing timeline. Scan cost
 *     is paid once per demo (sub-second for typical demos).
 *
 *   MVD_NextFrag_Available()
 *     True iff the pre-scan returned at least one event. An
 *     honest "unavailable" state when a demo genuinely has no
 *     frag events (e.g. warmup-only recording) or when the file
 *     couldn't be opened/parsed.
 *
 *   MVD_NextFrag_Query(lead_sec, out_raw, out_size, out_event_ms)
 *     The director's per-frame decision. Given the current
 *     `cl.servertime`, pick the fragger of the earliest future
 *     event whose `(event_time - lead_sec * 1000)` has been
 *     crossed. Returns false when no such event exists.
 *
 *   MVD_NextFrag_Reset()
 *     Full wipe — timeline + path latch. Called on demo end /
 *     mode leaving MVD / playlist transition.
 *
 * Storage is per-process in-memory; NO persistent disk index.
 */

#include "client.h"
#include "mvd_nextfrag.h"
#include "server/server.h"     /* MVD_PreScanFrags */
#include <float.h>             /* FLT_MAX — countdown sentinel */

/* Debug cvar owned by the demo-player overlay module (see its
 * Cvar_Get in dp_init). Referenced here so the backend can
 * trace its decisions without adding a getter. */
extern cvar_t *cl_demoplayer_nextfrag_debug;

typedef struct {
    int  servertime_ms;   /* cl.servertime at the wire event */
    char raw_name[16];    /* raw MVD player name — chase-target ready */
} nf_event_t;

#define NF_INITIAL_CAP   128
#define NF_MAX_EVENTS    16384   /* guard against pathological recordings */

/* Cluster-kill debounce. When multiple frags happen within this
 * window, we keep only the FIRST one — the user can't visually
 * process a flurry of POV switches in a short interval (the TZ
 * says "we won't even get to see the second one"), so the
 * director stays on the first fragger until the window passes. */
#define NF_DEBOUNCE_MS   2000

static nf_event_t *nf_events;
static int         nf_count;
static int         nf_capacity;
static int         nf_last_emitted_ms;   /* debounce reference for scan cb */

/* Path latch — same-path reopen keeps the existing timeline.
 * Demo source paths are not Quake asset names: they may include the
 * mod, demos/ subdirectories and a descriptive recording filename.
 * Keeping one in MAX_QPATH truncated names longer than 63 bytes, so
 * the per-frame OnDemoStart call never matched the latch and ran the
 * synchronous pre-scan again on every rendered frame. */
static char nf_path[MAX_OSPATH];

/* Query cursor — tracked lowest event index that could still be
 * in the future. Seek-backward / demo restart invalidates the
 * cursor; we detect that and rescan linearly from 0. */
static int nf_query_cursor;

/* One-shot console latch — print "unavailable" exactly once per
 * (demo, director-activation) edge so the user sees why the
 * mode isn't switching POV. Reset on wipe + on successful scan. */
static bool nf_unavailable_warned;

static void nf_ensure_capacity(void)
{
    if (nf_count >= nf_capacity) {
        int new_cap = nf_capacity ? nf_capacity * 2 : NF_INITIAL_CAP;
        if (new_cap > NF_MAX_EVENTS) new_cap = NF_MAX_EVENTS;
        if (new_cap == nf_capacity) return;   /* cap reached */
        nf_event_t *fresh = Z_Realloc(nf_events,
                                      sizeof(*fresh) * new_cap);
        if (!fresh) return;
        nf_events = fresh;
        nf_capacity = new_cap;
    }
}

void MVD_NextFrag_Reset(void)
{
    nf_count = 0;
    nf_query_cursor = 0;
    nf_unavailable_warned = false;
    nf_path[0] = 0;
    nf_last_emitted_ms = INT_MIN / 2;   /* first event always admitted */
    /* Keep the allocated buffer; next scan reuses it. Full free
     * happens only at process shutdown. */
}

/* Pre-scan callback — called once per frag event in file order.
 * Events within NF_DEBOUNCE_MS of the previously accepted one
 * are dropped (cluster-kill suppression): a POV swap the user
 * can't visually process is worse than staying on the prior
 * fragger until the burst passes. */
static void nf_prescan_cb(void *ud, int servertime_ms, const char *raw_name)
{
    (void)ud;
    if (!raw_name || !*raw_name) return;
    if (nf_count >= NF_MAX_EVENTS) return;

    if (servertime_ms - nf_last_emitted_ms < NF_DEBOUNCE_MS)
        return;   /* within the debounce window — drop */

    nf_ensure_capacity();
    if (nf_count >= nf_capacity) return;
    nf_event_t *e = &nf_events[nf_count++];
    e->servertime_ms = servertime_ms;
    Q_strlcpy(e->raw_name, raw_name, sizeof(e->raw_name));
    nf_last_emitted_ms = servertime_ms;
}

void MVD_NextFrag_OnDemoStart(const char *path)
{
    if (!path || !path[0]) {
        MVD_NextFrag_Reset();
        return;
    }

    /* Same-path — no-op. The overlay calls this every MVD tick
     * (to catch seamless demo-to-demo transitions that skip the
     * mode=NONE edge), so the hot path has to be cheap.
     *
     * Query handles its own seek-backward / restart detection
     * via the cursor rewind check, so we don't need to reset
     * the cursor here — and resetting it every frame would
     * force Query into an O(n) re-scan of the whole timeline
     * on every tick. */
    if (Q_stricmp(nf_path, path) == 0) return;

    /* New path — wipe timeline and rescan. */
    MVD_NextFrag_Reset();
    Q_strlcpy(nf_path, path, sizeof(nf_path));

    int ev = MVD_PreScanFrags(path, nf_prescan_cb, NULL);
    if (ev < 0) {
        Com_Printf("next frag: could not pre-scan \"%s\" "
                   "(unreadable / not an MVD demo)\n", path);
    } else if (cl_demoplayer_nextfrag_debug &&
               cl_demoplayer_nextfrag_debug->integer) {
        Com_Printf("next frag: pre-scanned \"%s\" — %d event%s\n",
                   path, ev, ev == 1 ? "" : "s");
    }

    /* Diagnostic: dump the timeline when debug is on. Short
     * demos (duel) print every event so we can compare against
     * the actual obituaries in the console log. Longer demos
     * (teamplay, 100+ events) print first 10 + last 3 to keep
     * the console readable without losing context. */
    if (cl_demoplayer_nextfrag_debug &&
        cl_demoplayer_nextfrag_debug->integer && nf_count > 0) {
        Com_Printf("next_frag timeline (%d events):\n", nf_count);
        if (nf_count <= 40) {
            for (int i = 0; i < nf_count; i++) {
                Com_Printf("  [%d] t=%dms %s\n", i,
                           nf_events[i].servertime_ms,
                           nf_events[i].raw_name);
            }
        } else {
            for (int i = 0; i < 10; i++) {
                Com_Printf("  [%d] t=%dms %s\n", i,
                           nf_events[i].servertime_ms,
                           nf_events[i].raw_name);
            }
            Com_Printf("  ... (%d events omitted) ...\n", nf_count - 13);
            for (int i = nf_count - 3; i < nf_count; i++) {
                Com_Printf("  [%d] t=%dms %s\n", i,
                           nf_events[i].servertime_ms,
                           nf_events[i].raw_name);
            }
        }
    }
    /* nf_count reflects what we actually recorded (bounded by
     * NF_MAX_EVENTS and any Z_Realloc failure). */
}

bool MVD_NextFrag_Available(void)
{
    return nf_count > 0;
}

int MVD_NextFrag_EventCount(void)
{
    return nf_count;
}

/* Convert the live MVD's server-side framenum to the same
 * "demo-time in ms" coordinate the scan uses. Scan records each
 * event at `(mvd->framenum - 1) * BASE_FRAMETIME`; matching that
 * formula here gives us a time base that:
 *   - starts at 0 at the demo's first frame (aligns with scan [0])
 *   - advances monotonically with demo progression
 *   - **survives demo seek** (critical — `cl.servertime` resets
 *     on seek because `cl.serverdelta` gets updated, so the old
 *     formula `now_ms = cl.servertime` would think the user was
 *     still near the demo start after they scrubbed to 8:00)
 *
 * Falls back to 0 if MVD isn't playing (the director tick gates
 * on mode == MVD2 before calling us, so this branch shouldn't
 * normally fire). */
static int nf_current_demo_ms(void)
{
    int framenum = 0;
    if (!MVD_GetDemoStatus(NULL, NULL, &framenum))
        return 0;
    int t = framenum - 1;
    if (t < 0) t = 0;
    return t * BASE_FRAMETIME;
}

bool MVD_NextFrag_Query(float lead_sec, char *out_raw, size_t out_size,
                        int *out_event_ms)
{
    if (out_raw && out_size) out_raw[0] = 0;
    if (out_event_ms)        *out_event_ms = 0;
    if (nf_count <= 0)       return false;

    int now_ms = nf_current_demo_ms();
    int lead_ms = (int)(lead_sec * 1000.0f);
    if (lead_ms < 0) lead_ms = 0;

    bool debug = cl_demoplayer_nextfrag_debug &&
                 cl_demoplayer_nextfrag_debug->integer;
    static int last_debug_print_ms;
    bool debug_fire = debug && (cls.realtime - last_debug_print_ms >= 500);

    /* Seek-backward detection: if the cursor points past an
     * event whose time is >= now_ms, rewind to 0 and rescan.
     * Linear scan from 0 is fine — event count is bounded to
     * NF_MAX_EVENTS and each query runs once per frame. */
    if (nf_query_cursor > 0 && nf_query_cursor <= nf_count) {
        if (nf_events[nf_query_cursor - 1].servertime_ms >= now_ms)
            nf_query_cursor = 0;
    }

    /* Skip past events whose time has already passed. */
    while (nf_query_cursor < nf_count &&
           nf_events[nf_query_cursor].servertime_ms <= now_ms)
        nf_query_cursor++;

    if (nf_query_cursor >= nf_count) {
        if (debug_fire) {
            Com_Printf("next_frag: now=%dms frame=%d cursor=%d/%d — past last event, idle\n",
                       now_ms, cl.frame.number, nf_query_cursor, nf_count);
            last_debug_print_ms = cls.realtime;
        }
        return false;   /* no future event in timeline */
    }

    const nf_event_t *next = &nf_events[nf_query_cursor];

    if (debug_fire) {
        int gap = next->servertime_ms - now_ms;
        Com_Printf("next_frag: now=%dms frame=%d next=\"%s\"@%dms gap=%dms lead=%dms fire=%s\n",
                   now_ms, cl.frame.number,
                   next->raw_name, next->servertime_ms,
                   gap, lead_ms,
                   gap <= lead_ms ? "YES" : "no");
        last_debug_print_ms = cls.realtime;
    }

    /* Fire decision: event within the lead window? Switch POV
     * now so the director lands on the fragger `lead_sec` ahead
     * of the wire event. */
    if (next->servertime_ms - now_ms > lead_ms)
        return false;

    if (out_raw && out_size)
        Q_strlcpy(out_raw, next->raw_name, out_size);
    if (out_event_ms)
        *out_event_ms = next->servertime_ms;
    return true;
}

bool MVD_NextFrag_PopUnavailableWarning(void)
{
    if (nf_unavailable_warned) return false;
    nf_unavailable_warned = true;
    return true;
}

/* UI helper: seconds until the next frag event (the kill
 * itself), plus the target player. The director's POV switch
 * fires `lead_sec` before this moment, but users intuitively
 * interpret the countdown as "how long until the frag I'm
 * watching for" — not "how long until POV changes". Returning
 * time-to-event matches that mental model.
 *
 * Non-mutating (doesn't touch nf_query_cursor so the director's
 * own state tracking isn't disturbed). */
float MVD_NextFrag_PeekNextSwitch(float lead_sec,
                                  char *out_target_raw,
                                  size_t out_size)
{
    (void)lead_sec;   /* lead is director-internal; countdown is
                         measured to the event itself. */
    if (out_target_raw && out_size) out_target_raw[0] = 0;
    if (nf_count <= 0) return FLT_MAX;

    int now_ms = nf_current_demo_ms();

    /* Find the earliest future event. Linear scan — n ≤
     * NF_MAX_EVENTS, called at overlay-frame rate, cheap. */
    for (int i = 0; i < nf_count; i++) {
        if (nf_events[i].servertime_ms <= now_ms)
            continue;   /* already passed */
        int delta_ms = nf_events[i].servertime_ms - now_ms;
        if (out_target_raw && out_size)
            Q_strlcpy(out_target_raw, nf_events[i].raw_name, out_size);
        return (float)delta_ms / 1000.0f;
    }
    return FLT_MAX;   /* no more events in timeline */
}
