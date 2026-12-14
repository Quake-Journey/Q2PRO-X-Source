/*
===========================================================================
live_item_timers.h — Q2PRO-X 1.5 live multiplayer item respawn timers

A native replacement for the legacy "press a bind, play a WAV with a
baked countdown" item-timing habit.  Unlike the DEMO item timers
(`demo_item_timers.c`, gated on demo playback with MVD pre-scan data),
this module is a LIVE gameplay HUD element:

  • manual timers      — the player presses a bind when they see an item
                         taken (`it_start <id>` / `it_cancel <id>`);
  • own-pickup timers  — auto-start when the local player picks an item up
                         (read from STAT_PICKUP_STRING / STAT_PICKUP_ICON);
  • learned intervals  — derived (session-only) per BSP instance from
                         PVS-only world observation (opt-in, cl_it_learn);
  • a compact 2D HUD strip with item icons + countdowns.

Anti-cheat boundary (binding, see TZ §10): NO wallhack labels, NO
through-wall positions, NO server-only hidden state, NO demo pre-scan.
Every prediction comes from the player's own actions or an honest
per-item fallback the user configured.

Standalone catalog (TZ Q11): borrows stable icon names from the demo
strip / vis_items but does NOT refactor those accepted subsystems.

Public surface (hook sites are the Codex-binding answers, 2026-07-05):
  CL_InitLocal   -> LiveIT_Init            (cvars + commands)
  CL_Shutdown    -> LiveIT_Shutdown
  CL_ClearState  -> LiveIT_Reset           (wipe timers/learned on map/dc)
  CL_UpdateConfigstring -> LiveIT_Configstring (new match clears warmup state)
  CL_PrepRefresh -> LiveIT_RegisterMedia   (cache 2D item pics)
  CL_RegisterSounds -> LiveIT_RegisterSounds (cache optional warn sfx)
  CL_Frame       -> LiveIT_Frame(msec)     (own-pickup + countdown tick)
  SCR_Draw2D     -> LiveIT_DrawHUD(w,h,font)(HUD strip)
  SCR_UpdateScreen before UI_Draw -> LiveIT_DrawHUDInMenu (optional menu layer)
===========================================================================
*/

#pragma once

#include "shared/shared.h"

/* Existing timer safe inset for the standard OpenFFA/OpenTDM/OpenTDM-X
 * Frags/Rank/Time corner. Timer strips use it vertically; console chrome
 * uses the same HUD-space reserve horizontally, left of that corner. */
#define Q2PX_MOD_HUD_TOPRIGHT_INSET 80

void LiveIT_Init(void);
void LiveIT_Shutdown(void);
void LiveIT_Reset(void);
void LiveIT_OnSeek(void);
void LiveIT_Configstring(int index, const char *value);
void LiveIT_RegisterMedia(void);
void LiveIT_RegisterSounds(void);
void LiveIT_Frame(int msec);
void LiveIT_DrawHUD(int hud_width, int hud_height, int font_pic);
void LiveIT_DrawHUDInMenu(int hud_width, int hud_height, int font_pic);

/* Cancel only automatic-source timers (authorization loss); manual timers stay.
 * Called from live_item_timer_auth.c. */
void LiveIT_CancelAutoTimers(void);
