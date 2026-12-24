/*
Copyright (C) 2003-2008 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#pragma once

#include "common/net/net.h"
#include "client/client.h"

typedef enum {
    UIMENU_NONE,
    UIMENU_DEFAULT,
    UIMENU_MAIN,
    UIMENU_GAME
} uiMenu_t;

/*
 * serverslot_t -- server entry in the browser list.
 * Variable-length: name[] at end holds column data accessed via UI_GetColumn().
 * Fields rules[] and players[] hold formatted column strings.
 */
typedef struct {
    enum {
        SLOT_IDLE,
        SLOT_PENDING,
        SLOT_ERROR,
        SLOT_VALID
    } status;
    netadr_t    address;
    char        *hostname;  // original domain name, only used for favorites
    int         numRules;
    char        *rules[64]; // MAX_STATUS_RULES
    int         numPlayers;
    char        *players[64]; // MAX_STATUS_PLAYERS
    unsigned    timestamp;
    uint32_t    color;
    /* RECON-1 saved metadata remains authoritative while live status updates
     * replace only transient hostname/map/player/ping fields. */
    bool        history_entry;
    char        saved_gamedir[MAX_QPATH];
    char        saved_utc[21];
    char        saved_local[32];
    char        live_map[MAX_QPATH];
    char        name[1];
} serverslot_t;

typedef struct {
    netadr_t address;
    char endpoint[MAX_QPATH];
    char gamedir[MAX_QPATH];
    char last_played_utc[21];
    char last_played_local[32];
} ui_history_server_t;

/* Column indices for UI_GetColumn(slot->name, col) */
#define SB_COL_NAME    0
#define SB_COL_MOD     1
#define SB_COL_MAP     2
#define SB_COL_PLAYERS 3
#define SB_COL_RTT     4
#define SB_COL_MAX     5

/* Column data accessor (implemented in ui.c) */
char           *UI_GetColumn(char *s, int n);

/* The browser hostname for a connected address, or NULL (Q2PRO-X 1.5). */
const char     *UI_ServerHostnameFor(const netadr_t *adr);

/* Public API for modern server browser frontend (implemented in servers.c) */
int             UI_GetServerCount(void);
serverslot_t   *UI_GetServerSlot(int index);
int             UI_GetSelectedServer(void);
void            UI_TriggerServerRefresh(const char *args);
void            UI_TriggerServerHistory(const ui_history_server_t *entries,
                                        int count);
bool            UI_IsServerPinging(void);
bool            UI_ServerListFromCache(void);
void            UI_CancelServerRefresh(void);
int             UI_DebugPingSends(void);
void            UI_DebugArmSendSink(bool arm);
void            UI_DebugSortServers(void);
int             UI_DebugServerCount(void);
const char     *UI_DebugGetArgs(void);
const char     *UI_GetServerStatus(void);

/* Q2PRO-X: single-slot refresh. Updates slot->timestamp to the current
 * event time (so UI_StatusEvent's `ping = com_eventTime - timestamp`
 * calculation uses a fresh reference when the response arrives) and
 * fires a status request to the slot's address. Returns false if the
 * index is out of range. Matches the legacy PingSelected flow without
 * replacing the slot itself — the caller keeps its current slot data
 * visible until the response arrives. */
bool            UI_RefreshServerSlot(int index);

#if USE_UI
void        UI_Init(void);
void        UI_Shutdown(void);
void        UI_ModeChanged(void);
void        UI_KeyEvent(int key, bool down);
void        UI_CharEvent(int key);
void        UI_TextEvent(const char *utf8);
void        UI_Draw(unsigned realtime);
void        UI_WeatherDraw(unsigned realtime);
void        UI_WeatherAudio(void);
/* Q2PRO-X startup Intro presentation is deliberately outside UI_Draw's
 * ordinary batched menu.  false draws fullscreen additions below the menu;
 * true draws logo-local additions after the complete interactive menu. */
void        UI_DrawStartupIntroPresentation(bool foreground);
/* True only while the exact modern top-level menu needs smooth Intro or
 * persistent Q2PRO-X logo-light animation. */
bool        UI_Q2PROXMenuLogoEffectsActive(void);
/* Q2PRO-X 2026-07-21 — reuse the persistent logo compositor inside the
 * shader-prewarm preparation window (persistent masters only; no Intro). */
void        UI_DrawPrepWindowLogoEffect(bool foreground, int width, int height,
                                        int lx, int ly, int lw, int lh);
void        UI_OpenMenu(uiMenu_t menu);
bool        UI_ConsoleSetting(const char *name, bool open);
/* Q2PRO-X 1.6 MAPGEN-1 - the generator's modal notice: a refusal shown
   where it was asked for, with one OK button. Silent when no menu is
   open, so a console run is unaffected. */
void        UI_MapGen_Notice(const char *title, const char *body);
/* The same panel with a body that is recomposed every frame: a build takes
   minutes, and a window that showed the words it was opened with would lie
   for most of the time it is up. */
typedef void (*mapgen_notice_body_t)(char *out, size_t size, bool ru);
void        UI_MapGen_LiveNotice(const char *title, mapgen_notice_body_t body);
/* The same panel with two buttons, for the one case that is a question: the
   build is alive and only the player can say whether ending it is meant.
   False when there was no menu to ask in. */
typedef void (*mapgen_notice_confirm_fn)(void);
/* One line of the map list: what it is called, what it is doing, and whether
   that is still happening. */
#define MGN_ROWS_MAX   128
typedef struct {
    char name[64];
    char status[64];
    bool building;
} mapgen_notice_row_t;
/* Asked for on every frame that draws the list, because a map being built has
   to move from "generating" to "ready" while somebody is looking at it. */
typedef int  (*mapgen_notice_rows_fn)(mapgen_notice_row_t *out, int max);
typedef void (*mapgen_notice_choose_fn)(const char *name);
bool        UI_MapGen_MapList(const char *title, mapgen_notice_rows_fn rows,
                              mapgen_notice_choose_fn choose);
bool        UI_MapGen_Confirm(const char *title, const char *body,
                              const char *confirm_label,
                              mapgen_notice_confirm_fn on_confirm);
/* The same question, asked wherever the player is: it opens a menu when there
   is none. For the one case that must never be skipped - the game closing
   while a build is running. */
bool        UI_MapGen_ConfirmUrgent(const char *title, const char *body,
                                    const char *confirm_label,
                                    mapgen_notice_confirm_fn on_confirm);
void        UI_Frame(int msec);
void        UI_StatusEvent(const serverStatus_t *status);
void        UI_WatchStatus(const serverStatus_t *status, unsigned ping);
void        UI_ErrorEvent(const netadr_t *from);
void        UI_MouseEvent(int x, int y);
bool        UI_IsTransparent(void);
int         UI_VisualWorldMode(void); // 1: on-screen settings, 2: reticle comparison
const char *UI_GetActiveMenuName(void);
/* Process-lifetime evidence for startup flows: counts successful pushes of
 * the actual top-level main menu, and deliberately survives UI restarts. */
unsigned    UI_GetMainMenuOpenCount(void);
int         UI_GetMenuStack(const char **names, int *cursors, int max_depth);
void        UI_SetMenuCursor(int item_index);
void        UI_ReloadMenuProfile(void);   /* Q2PRO-X 1.5 — live cl_q2prox_menu_profile reload (no vid_restart) */
/* Q2PRO-X 1.5 Network God — ask for the first-use Automatic permissions.
 * Cancel returns the mode cvar to `previous_mode`; only a confirmation writes
 * cl_network_god_auto_confirmed and selects Automatic. */
void        UI_NetworkGod_RequestAutoConfirm(int previous_mode);

/* Q2PRO-X 1.5 — the music buttons beside the main-menu wordmark.  The mute they
 * apply is a gain on the raw music stream, never a volume cvar, so the sound
 * layer reads it the same way it reads the map-load ramp: Tick() moves it,
 * MuteGain() only looks. */
void        Q2PX_MusicButtons_Tick(void);
float       Q2PX_MusicButtons_MuteGain(void);
void        Q2PX_MusicButtons_Reset(void);
bool        Q2PX_MusicButtons_Click(int x, int y);
const char *Q2PX_MusicButtons_HotHint(void);
void        Q2PX_MusicButtons_Draw(int logo_x, int logo_y, int logo_w,
                                   int logo_h, double visual_seconds,
                                   float menu_alpha);
void        Q2PX_MusicButtons_Info_f(void);
void        Q2PX_MusicButtons_DrawPreview(int x, int y);
void        Q2PX_MusicButtons_Test_f(void);
void        Q2PX_MusicButtons_MuteProbe_f(void);
#else
#define     UI_Init()               (void)0
#define     UI_Shutdown()           (void)0
#define     UI_ModeChanged()        (void)0
#define     UI_KeyEvent(key, down)  (void)0
#define     UI_CharEvent(key)       (void)0
#define     UI_TextEvent(utf8)      (void)0
#define     UI_Draw(realtime)       (void)0
#define     UI_WeatherDraw(realtime) (void)0
#define     UI_WeatherAudio()       (void)0
#define     UI_DrawStartupIntroPresentation(foreground) (void)0
#define     UI_Q2PROXMenuLogoEffectsActive() false
#define     UI_DrawPrepWindowLogoEffect(fg, w, h, lx, ly, lw, lh) (void)0
#define     UI_DebugSortServers()  (void)0
#define     UI_OpenMenu(menu)       (void)0
#define     UI_MapGen_Notice(t, b)  (void)0
#define     UI_MapGen_LiveNotice(t, b) (void)0
#define     UI_MapGen_Confirm(t, b, l, f) false
#define     UI_MapGen_ConfirmUrgent(t, b, l, f) false
#define     UI_MapGen_MapList(t, r, c) false
#define     UI_Frame(msec)          (void)0
#define     UI_StatusEvent(status)  (void)0
#define     UI_WatchStatus(status,ping) (void)0
#define     UI_ErrorEvent(from)     (void)0
#define     UI_MouseEvent(x, y)     (void)0
#define     UI_IsTransparent()      true
#define     UI_VisualWorldMode()    0
#define     UI_GetActiveMenuName()  NULL
#define     UI_GetMainMenuOpenCount() 0u
#define     UI_GetMenuStack(n, c, m) 0
#define     UI_SetMenuCursor(i)     (void)0
#define     UI_ReloadMenuProfile()  (void)0
#define     UI_NetworkGod_RequestAutoConfirm(previous_mode) (void)0
#define     Q2PX_MusicButtons_Tick()        (void)0
#define     Q2PX_MusicButtons_MuteGain()    (1.0f)
#define     Q2PX_MusicButtons_Reset()       (void)0
#define     Q2PX_MusicButtons_Click(x, y)   (false)
#define     Q2PX_MusicButtons_HotHint()     NULL
#define     Q2PX_MusicButtons_Draw(lx, ly, lw, lh, s, a) (void)0
#endif
