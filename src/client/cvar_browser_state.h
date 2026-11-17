/*
 * Q2PRO-X cvar browser sidecar user state.
 *
 * Mirrors the demo browser's user-state pattern: favorites are user
 * intent, not engine configuration, so they live in a sidecar file
 * outside `q2pro-x.cfg` to survive config resets and to avoid
 * polluting the main config with browser navigation state.
 *
 * Storage path:
 *   baseq2/q2pro-x/cvar_browser_state.txt
 *
 * Versioned tagged text format:
 *   # Q2PRO-X cvar browser user state
 *   version 1
 *   favorite "cl_demo_browser_fullscreen"
 *   favorite "cl_predict_rockets"
 *
 * Unknown tags are skipped on read so future versions can add more
 * row kinds without a file migration. Unknown versions are also
 * tolerated — read what you can, discard what you can't.
 *
 * Identity: canonical cvar name from the registry. Comparison is
 * case-insensitive (Q_stricmp); cvar names are ASCII so no UTF-8
 * concerns.
 */
#ifndef Q2PROX_CVAR_BROWSER_STATE_H
#define Q2PROX_CVAR_BROWSER_STATE_H

#include <stdbool.h>

/* Lifecycle. Init registers commands and lazily defers load until
 * the browser opens. Shutdown frees dynamic state. */
void CBS_Init(void);
void CBS_Shutdown(void);

/* Lazy loader — safe to call repeatedly. The first call reads the
 * sidecar file; subsequent calls are no-ops until CBS_MarkDirty() or
 * a save fires. */
void CBS_EnsureLoaded(void);

/* Force a reload from disk on the next EnsureLoaded(). Useful for
 * test commands; not part of normal flow. */
void CBS_MarkDirty(void);

/* Favorite query / mutate. `name` is a canonical cvar name. */
bool CBS_IsFavorite(const char *name);
void CBS_SetFavorite(const char *name, bool favorite);
void CBS_ToggleFavorite(const char *name);
int  CBS_FavoriteCount(void);

/* Iterate favorites by index. Returns NULL when out of range. The
 * returned pointer is owned by this module and is valid until the
 * next mutation. */
const char *CBS_FavoriteAt(int idx);

/* Optional maintenance: walk the favorites list and drop entries
 * whose names are not present in the current cvar registry. Returns
 * the number of entries removed. Wired to console command
 * `cvar_browser_favorites_prune`. */
int CBS_PruneMissingFavorites(void);

#endif /* Q2PROX_CVAR_BROWSER_STATE_H */
