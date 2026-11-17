/*
 * Q2PRO-X demo browser sidecar user state.
 *
 * The central demo index (`demo_index.txt`) is an auto-generated cache
 * — safe to delete or rebuild at any time. User intent (favorites,
 * future recent/resume slots) MUST live in a separate file so it
 * survives index rebuilds. This module owns that sidecar.
 *
 * Storage path:
 *   baseq2/q2pro-x/demo_browser_state.txt
 *
 * Versioned tagged text format:
 *   # Q2PRO-X demo browser user state
 *   version 1
 *   favorite "demos/example.dm2"
 *   favorite "demos/matches/final.mvd2.gz"
 *
 * Unknown tags are skipped on read so future versions can add
 * "recent" / "resume" rows without a file migration. Unknown
 * versions are also tolerated — read what you can, discard what
 * you can't.
 *
 * Path identity is the raw `di_entry_t.path` (no display
 * normalization). Comparison via `FS_pathcmp`, mirroring the index.
 */
#ifndef Q2PROX_DEMO_BROWSER_STATE_H
#define Q2PROX_DEMO_BROWSER_STATE_H

#include <stdbool.h>

/* Lifecycle. Init registers commands and lazily defers load until
 * the browser opens. Shutdown frees dynamic state. */
void DBS_Init(void);
void DBS_Shutdown(void);

/* Lazy loader — safe to call repeatedly. The first call reads the
 * sidecar file; subsequent calls are no-ops until DBS_MarkDirty() or
 * a save fires. */
void DBS_EnsureLoaded(void);

/* Force a reload from disk on the next EnsureLoaded(). Useful for
 * test commands; not part of normal flow. */
void DBS_MarkDirty(void);

/* Favorite query / mutate. `path` is a raw demo index path. */
bool DBS_IsFavorite(const char *path);
void DBS_SetFavorite(const char *path, bool favorite);
void DBS_ToggleFavorite(const char *path);
int  DBS_FavoriteCount(void);

/* Iterate favorites by index. Returns NULL when out of range. The
 * returned pointer is owned by this module and is valid until the
 * next mutation. */
const char *DBS_FavoriteAt(int idx);

/* Optional maintenance: walk the favorites list and drop entries
 * whose paths are not present in the current demo index. Returns
 * the number of entries removed. Wired to console command
 * `demo_browser_favorites_prune`. */
int DBS_PruneMissingFavorites(void);

#endif /* Q2PROX_DEMO_BROWSER_STATE_H */
