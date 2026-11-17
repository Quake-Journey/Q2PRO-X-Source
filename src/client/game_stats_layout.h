/*
 * Q2PRO-X 1.5 — Game Statistics persistent layout state.
 *
 * ONE owner for everything the user arranged by hand, and nothing else.
 *
 * Persisted: column proportions, detail pane open/closed and its width, sort
 * column and direction, collapsed mode sections.  All NORMALIZED — a pixel
 * width saved at 3840x2160 is meaningless at 1280x720, and restoring it is
 * worse than not restoring anything.
 *
 * Never persisted: search text, selected row, scroll position, keyboard focus,
 * hover, or an in-flight playback action.  Those are navigation, not layout,
 * and a session that reopens mid-search is a bug, not a feature.
 *
 * The serialized form is a single versioned GLOBAL cvar.  Anything that does
 * not parse cleanly falls back to defaults in full — a half-applied layout is
 * how a corrupt string turns into an unusable overlay.
 */
#ifndef Q2PROX_GAME_STATS_LAYOUT_H
#define Q2PROX_GAME_STATS_LAYOUT_H

#include "client/demo_library.h"

#define GSL_VERSION         1
#define GSL_MAX_TABS        7
#define GSL_MAX_COLS        10

/* Bounds.  A proportion outside these cannot be produced by dragging and can
 * only come from a hand-edited or corrupt string. */
#define GSL_COL_MIN         0.02f
#define GSL_COL_MAX         0.90f
#define GSL_DETAIL_MIN      0.12f
#define GSL_DETAIL_MAX      0.66f

typedef struct {
    int     num_col[GSL_MAX_TABS];
    float   col[GSL_MAX_TABS][GSL_MAX_COLS];    /* proportions, sum == 1 */
    bool    detail_open[GSL_MAX_TABS];
    float   detail_frac[GSL_MAX_TABS];
    int     sort_col[GSL_MAX_TABS];
    bool    sort_desc[GSL_MAX_TABS];
    bool    collapsed[DLI_MODE_COUNT];
} gsl_state_t;

/* Everything closed, nothing sized: the state a first run must produce. */
void GSL_Defaults(gsl_state_t *st);

/* Parse a serialized layout.  On ANY structural problem the state is left at
 * defaults and false is returned; there is no partial acceptance. */
bool GSL_Parse(const char *text, gsl_state_t *st);

/* Serialize.  Round-trips exactly through GSL_Parse. */
void GSL_Serialize(const gsl_state_t *st, char *out, size_t out_size);

/* Clamp/renormalize in place.  Used after a drag, before writing. */
void GSL_Sanitize(gsl_state_t *st);

#endif /* Q2PROX_GAME_STATS_LAYOUT_H */
