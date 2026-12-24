/*
 * serverbrowser -- modern server browser overlay for Q2PRO-X
 *
 * Windowed overlay with server list, search, filters, sorting, details pane,
 * source presets, and mouse-first UX. Uses the existing servers.c backend
 * via public getter API.
 */

#pragma once

/* Register cvars + commands. Called from CL_InitLocal. */
void SB_Init(void);

/* Deregister commands, free dynamic data. */
void SB_Shutdown(void);

/* Re-register media (Cyrillic-capable atlas handle) on vid_restart.
 * Mirrors CB_RegisterMedia / DB_RegisterMedia. */
void SB_RegisterMedia(void);

/* Draw the overlay if visible. Called from SCR_Draw2D.
 * Pass hud dimensions and font handle from screen.c static state. */
void SB_Draw(int hud_width, int hud_height, int font_pic);

/* Returns true if overlay is visible and capturing input. */
bool SB_IsActive(void);

/* Handle a key event. Returns true if consumed. */
bool SB_KeyEvent(int key, bool down);

/* Handle mouse move (raw pixel coords from OS). */
void SB_MouseEvent(int x, int y);

/* Handle a character input event for search bar. Returns true if consumed. */
bool SB_CharEvent(int ch);

/* Return the user-configured text scale factor for the overlay. */
float SB_GetScale(void);

/* Q2PRO-X OLED follow-up 3: returns true when the server browser is
 * currently using the full-window workspace (pillarbox free area) rather
 * than the content-rect workspace. Only true when
 * cl_serverbrowser_pillarbox_workspace is enabled AND pillarbox is active
 * (scr_present.active). Used by SCR_UpdateScreen to decide whether to
 * reset the presentation rect before calling SB_Draw, and by SB itself
 * to choose between content-local and full-window mouse gating. */
bool SB_IsWorkspaceFull(void);

void CL_RequestWatchedStatus(const netadr_t *address);
bool SB_WatchFullRow(serverslot_t *slot);
void SB_WatchFrame(void);
bool SB_WatchReply(const netadr_t *address, const char *info, int players, unsigned sent);
void SB_WatchDraw(int width, int height, qhandle_t font);
