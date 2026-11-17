/*
 * modhelp — in-game mod command overlay (Phase 3 + Phase 4-6)
 *
 * Interactive paged overlay with exec/prompt entries, external file loading,
 * row selection, inline prompt input, fullscreen toggle, smart suggestions,
 * search, pinned commands, and local overrides.
 */

#pragma once

/* Register cvars + commands. Called from CL_InitLocal. */
void MH_Init(void);

/* Deregister commands, free dynamic data. */
void MH_Shutdown(void);

/* Draw the overlay if visible. Called from SCR_Draw2D.
 * Pass hud dimensions and font handle from screen.c static state. */
void MH_Draw(int hud_width, int hud_height, int font_pic);

/* Returns true if overlay is visible and capturing input. */
bool MH_IsActive(void);

/* Handle a key event. Returns true if consumed. */
bool MH_KeyEvent(int key, bool down);

/* Handle mouse move (raw pixel coords from OS). */
void MH_MouseEvent(int x, int y);

/* Handle a character input event for inline prompt. Returns true if consumed. */
bool MH_CharEvent(int ch);
