/*
 * Q2PRO-X In-Game Cvar Reference Overlay.
 *
 * Two-pane overlay (search + scrollable list on the left, detail pane on
 * the right) that lets the user browse every registered cvar, read its
 * current value, description, allowed values, and source (Q2PRO /
 * Q2PRO-server / Q2PRO-X).
 *
 * Shares the metadata registry with the inline console cvar info feature
 * (see `q2prox_cvar_info.h`) so descriptions and values hints are
 * maintained in exactly one place.
 *
 * Visual / alpha conventions: the browser owns its own background alpha via
 * `cl_cvar_browser_alpha` (independent from `scr_alpha`) and optionally
 * participates in the OLED UI-protection breathe via
 * `SCR_OledGetUiAlpha()`.
 *
 * Integration points (callers):
 *   - `CB_Init()`              called from `CL_InitLocal()` to register
 *                              cvars and commands.
 *   - `CB_Draw(w, h, font)`    called from `SCR_Draw2D()` each frame.
 *   - `CB_IsActive()`          gate for input routing.
 *   - `CB_KeyEvent(key, down)` called from `keys.c` before normal bind dispatch.
 *   - `CB_CharEvent(ch)`       called from `keys.c` character input path.
 *   - `CB_MouseEvent(x, y)`    called on mouse motion (raw pixel coords).
 */

#pragma once

#include <stdbool.h>

void CB_Init(void);
void CB_Shutdown(void);
void CB_RegisterMedia(void);
void CB_Draw(int hud_width, int hud_height, int font_pic);
bool CB_IsActive(void);
bool CB_KeyEvent(int key, bool down);
bool CB_CharEvent(int ch);
/* Q2PRO-X 2026-04-28 Phase 2: route a UTF-8-encoded codepoint chunk
 * (Win32 WM_CHAR pipeline → Key_TextEvent) into the cvar browser's
 * search field.  Accepts the full UTF-8 byte sequence (1–4 bytes for
 * one codepoint).  ASCII passes through unchanged so RU and EN typing
 * share the same code path; printable codepoints are appended to
 * cb_search_buf as UTF-8 bytes. */
void CB_TextEvent(const char *utf8);
void CB_MouseEvent(int x, int y);

/* Q2PRO-X 2026-04-27: signal to the screen draw order that the
 * console should be drawn ABOVE the cvar browser.  Set by the
 * cvar-row Execute action (TZ §1.3 + §2 P1) so the prefilled
 * `<cvar_name> ` prompt is visible while the browser stays open
 * in the background.  Returns false the rest of the time, which
 * preserves the normal startup behaviour where the browser draws
 * above the disconnected fullscreen console. */
bool CB_WantsConsoleOnTop(void);

/* Read-only selection mode for personal menus. Uses the SAME All catalog,
 * search and detail card; selection never runs a command or changes a cvar.
 * kind: 0=cvar, 1=native command, 2=quick-command stable id. */
typedef void (*cb_menu_pick_t)(const char *name, int kind);
void CB_PickForMenu(cb_menu_pick_t selected);
void CB_CancelMenuPick(void);
