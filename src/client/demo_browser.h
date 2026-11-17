/*
 * Q2PRO-X modern demo browser overlay.
 *
 * Part of the Q2PRO-X overlay family, sitting next to
 * `serverbrowser.c` and `cvar_browser.c`. Backed by the central demo
 * index (`demo_index.{c,h}`) — the browser never parses demos
 * directly, it only displays and filters the index.
 *
 * Integration points mirror SB_* / CB_*:
 *   DB_Init()                 — register cvars + commands (CL_InitLocal)
 *   DB_Shutdown()             — free dynamic state (CL_Shutdown)
 *   DB_Draw(w, h, font)       — called from SCR_Draw2D
 *   DB_IsActive()             — gate for input routing
 *   DB_KeyEvent(key, down)    — keys.c pre-bind dispatch
 *   DB_CharEvent(ch)          — keys.c character input
 *   DB_MouseEvent(x, y)       — windows/client.c mouse motion
 *
 * Architect decisions locked in
 * `MD/answers/undated/answer_questions_demo_browser_demo_player_phase1_architecture.md`.
 * Legacy `ui/demos.c` stays untouched — this is an additive browser.
 */
#ifndef Q2PROX_DEMO_BROWSER_H
#define Q2PROX_DEMO_BROWSER_H

#include <stdbool.h>

void DB_Init(void);
void DB_Shutdown(void);
void DB_Draw(int hud_width, int hud_height, int font_pic);
bool DB_IsActive(void);
bool DB_KeyEvent(int key, bool down);
bool DB_CharEvent(int ch);
void DB_MouseEvent(int x, int y);
/* Re-register media (Cyrillic-capable atlas handle) on vid_restart. */
void DB_RegisterMedia(void);

/* Console commands registered by DB_Init:
 *   demo_browser_open
 *   demo_browser_close
 *   demo_browser_toggle
 */

#endif /* Q2PROX_DEMO_BROWSER_H */
