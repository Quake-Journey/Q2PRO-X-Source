/* Demo Browser projection over the shared Demo Library snapshot.
 * Discovery, metadata and the disk cache belong to demo_library.c.
 * User intent (favorites etc.) belongs to a separate sidecar.
 * EnsureLoaded publishes the latest snapshot without parsing on the UI thread.
 */
#ifndef Q2PROX_DEMO_INDEX_H
#define Q2PROX_DEMO_INDEX_H

#include "shared/shared.h"

/* Demo type classification. Kept as a small enum so the browser can
 * filter on it cleanly via the search query `type:dm2` / `type:mvd2`. */
typedef enum {
    DI_TYPE_UNKNOWN = 0,
    DI_TYPE_DM2,
    DI_TYPE_MVD2,
} di_type_t;

/* Entry flags bitmask.
 *
 *   DI_FLAG_BROKEN  — file couldn't be opened or the stream had no
 *                     readable first message. The entry is listed but
 *                     genuinely unplayable.
 *   DI_FLAG_MVD     — type tag hint (mostly redundant with `type`,
 *                     kept for format compat).
 *   DI_FLAG_PARTIAL — file opened and the first message was read, but
 *                     the metadata parser couldn't collect the full
 *                     server/player picture. The file IS still
 *                     playable — the browser just has less to show.
 *                     A one-shot opportunistic refresh during real
 *                     playback can upgrade such entries to full when
 *                     live client state supplies the missing bits.
 *   DI_FLAG_PACKED  — entry was found inside an engine-visible pack /
 *                     container, not on raw disk. Hidden in the
 *                     browser by default; user can opt in via
 *                     `cl_demo_browser_show_packed`.
 */
#define DI_FLAG_BROKEN             0x0001
#define DI_FLAG_MVD                0x0002
#define DI_FLAG_PARTIAL            0x0004
#define DI_FLAG_PACKED             0x0008

/*
 * Per-entry record. Strings are owned — freed by DI_Shutdown / rebuild.
 * Field contract per architect decision Q4:
 *   Guaranteed: path, type, size, mtime, map, pov, flags
 *   Extended (v1): mod, players
 *   Deferred: duration, final_score, scoreboard summary
 */
typedef struct di_entry_s {
    char       *path;             /* exact @base/mod/path or @home/mod/path */
    char       *source_mod;       /* physical storage mod, distinct from recorded mod */
    char       *filename;         /* basename of path, byte-exact like `path`. */
    char       *display_filename; /* basename sanitised for UI rendering —
                                   * bytes outside the Quake conchars safe
                                   * range become `?` so non-ASCII folder
                                   * names don't turn into mojibake. Never
                                   * pass this to engine I/O. */
    char       *display_path;     /* full path sanitised for UI rendering.
                                   * Same rule as display_filename. */
    char       *map;
    char       *pov;
    char       *mod;
    char       *players;
    /* Q2PRO-X 2026-04-28 demo metadata v2 — see demoInfo_t in
     * inc/client/client.h for the full per-field contract.  All
     * three CSV strings are owned (Z_Free in di_free_entry) and
     * may be NULL on legacy v1 entries; readers must fall back to
     * the single-value primaries (`map` / `mod` / `pov`) when an
     * aggregate field is missing. */
    char       *maps;
    char       *mods;
    char       *pov_keys;
    int         segment_count;
    int64_t     size;
    int64_t     mtime;
    di_type_t   type;
    unsigned    flags;
} di_entry_t;

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* Called once from CL_InitLocal — registers cvars + commands, schedules
 * lazy index load on first access. Does not parse demos synchronously
 * from here so early client boot stays fast. */
void DI_Init(void);

/* Release memory, deregister commands. Called from CL_Shutdown. */
void DI_Shutdown(void);

/* Publish the newest shared snapshot, invalidating borrowed entries only
 * when its revision changes. GetEntry/EntryCount do not refresh implicitly. */
bool DI_EnsureLoaded(void); /* true when the published projection changed */
void DI_BrowserOpened(void); /* load + at most one incremental request per open */
unsigned DI_Revision(void);
const char *DI_ResolveLegacyPath(const char *path);
/* Borrowed entry, valid until the next projection publication. Exact path
 * or legacy qualified path only; ambiguous basename matching is forbidden. */
const di_entry_t *DI_FindEntryByPath(const char *path);

/* Schedule a full background library rebuild across all source roots. */
void DI_Rebuild(void);

/* Incremental refresh: adds newly-seen demos, removes vanished ones,
 * reuses existing (size, mtime)-matched entries without re-parsing.
 * Cheaper than DI_Rebuild when the user just dropped new demos in. */
void DI_Refresh(void);

/* Read-only access to the in-memory entry array. Guaranteed non-null
 * after DI_EnsureLoaded, even if empty (returns count=0). */
int               DI_EntryCount(void);
const di_entry_t *DI_GetEntry(int index);

/* True while the shared library worker is busy. */
bool              DI_IsRebuilding(void);

/* String helper — returns the short "dm2" / "mvd2" / "?" label for the
 * given type. Used by browser columns and the query parser. */
const char       *DI_TypeLabel(di_type_t type);

/* Classify a demo path by its extension. Used by the playlist
 * module to dispatch the correct command (`demo` for .dm2 /
 * .dm2.gz, `mvdplay` for .mvd2 / .mvd2.gz). Returns
 * DI_TYPE_UNKNOWN for paths the scan wouldn't normally index;
 * callers can treat UNKNOWN as "best-effort .dm2". */
di_type_t         DI_TypeFromPath(const char *path);

/* One-shot opportunistic metadata refresh.
 *
 * Called from the demo player overlay once, at real playback-start
 * time, for the currently playing file. If the index entry for
 * `path` carries `DI_FLAG_PARTIAL` and live client state now
 * provides the missing bits (e.g. `cl.mapname`, `fs_game`,
 * `cl.clientinfo[].name`), the entry is upgraded in place and the
 * partial flag cleared in this projection only; live facts are not persisted
 * as recorded-stream metadata. No-op when the
 * entry is already full, when it is unreadable (DI_FLAG_BROKEN),
 * or when `path` isn't in the index at all.
 *
 * Idempotent — callers don't need to track their own latch; the
 * function itself is the refresh. */
void              DI_TryRefreshPartialFromLive(const char *path);

/* Safe display-label sanitiser — public so the browser and the
 * player can both run it on ad-hoc strings if needed.
 *
 * Escapes control bytes while retaining printable / UTF-8 bytes.
 * Never touches `src`;
 * useful both for the one-shot cache population at scan/load time
 * and for last-resort sanitising of a string the caller didn't
 * get from the index (e.g. `cls.servername`). */
void              DI_MakeDisplayLabel(char *dst, size_t dst_size,
                                      const char *src);

/* Console commands registered by DI_Init:
 *   demo_index_rebuild  — full rescan
 *   demo_index_refresh  — incremental
 */

#endif /* Q2PROX_DEMO_INDEX_H */
