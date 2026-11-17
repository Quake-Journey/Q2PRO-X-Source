/*
 * Q2PRO-X 1.5 — Game Statistics overlay.
 *
 * Integration points mirror the accepted Demo Browser (DB_*), so the two
 * overlays are routed, drawn and gated by exactly the same client plumbing.
 *
 *   GS_Init()               register cvars + commands (CL_InitLocal)
 *   GS_Shutdown()           release state (CL_Shutdown)
 *   GS_Draw(w, h, font)     called from SCR_Draw2D
 *   GS_IsActive()           gate for input routing
 *   GS_KeyEvent(key, down)  keys.c pre-bind dispatch
 *   GS_CharEvent(ch)        keys.c character input
 *   GS_MouseEvent(x, y)     windows/client.c mouse motion
 *   GS_RegisterMedia()      re-register the Cyrillic atlas on vid_restart
 *
 * Console commands: game_stats_open / game_stats_close / game_stats_toggle.
 * The Demo Library Module owns game_stats_refresh / rebuild / cache_clear /
 * info, because those are analysis operations rather than presentation.
 */
#ifndef Q2PROX_GAME_STATS_OVERLAY_H
#define Q2PROX_GAME_STATS_OVERLAY_H

#include <stdbool.h>

void GS_Init(void);
void GS_Shutdown(void);
void GS_Draw(int hud_width, int hud_height, int font_pic);
bool GS_IsActive(void);
bool GS_KeyEvent(int key, bool down);
bool GS_CharEvent(int ch);
void GS_MouseEvent(int x, int y);
void GS_RegisterMedia(void);
void GS_Open(void);
void GS_Fixture_Init(void);
void GS_Close(void);

/* Observable state for behavioral tests, same idea as DLI_QueryCount.
 * Focusing a field otherwise needs a click at coordinates that only exist
 * after a draw, and a test that cannot focus the field cannot prove the
 * field works. */
int         GS_DebugTab(void);
void        GS_DebugFocusAliases(void);
const char *GS_DebugFieldText(void);

/* The view the list actually draws: how many rows, what kind each one is, and
 * which section it belongs to.  A test that cannot see the view can only
 * check that the overlay did not crash. */
/* Run the corpus query the draw path would run.  Without it a test sees an
 * overlay that has never drawn, which is an empty result and proves
 * nothing about the tabs. */
/* The hint a control would show, asked without rendering a frame. */
const char *GS_DebugTipAt(int hud_w, int hud_h, int mx, int my);
int         GS_DebugTabRect(int tab, int *x, int *y, int *w, int *h);
/* Rectangle of a named control, so a test can point at it. */
int         GS_DebugCtlRect(const char *name, int *x, int *y,
                            int *w, int *h);
void        GS_DebugRequery(void);
/* Put the persistent layout back to its shipped defaults.  A case that
 * asserts a DEFAULT cannot inherit whatever this machine happens to have
 * saved, or the assertion measures the config instead of the code. */
void        GS_DebugResetLayout(void);
int         GS_DebugViewCount(void);
int         GS_DebugViewKind(int row);      /* 0 group, 1 data, -1 out of range */
int         GS_DebugViewMode(int row);
int         GS_DebugViewGroupCount(int row);
void        GS_DebugSetTab(int tab);
void        GS_DebugSetSearch(const char *text);
void        GS_DebugToggleGroup(int mode);
bool        GS_DebugSelectedIsPlayable(void);
void        GS_DebugSelect(int row);

#endif /* Q2PROX_GAME_STATS_OVERLAY_H */
