/* Incoming player-chat translation overlay for the open console. */

#pragma once

void CTO_Init(void);
void CTO_Shutdown(void);
void CTO_RegisterMedia(void);

bool CTO_IsActive(void);
float CTO_GetScale(void);
void CTO_Draw(int hud_width, int hud_height, int font_pic);
bool CTO_KeyEvent(int key, bool down);
void CTO_MouseEvent(int x, int y);
void CTO_OnConsoleClosed(void);
void CTO_OnDisconnect(void);
/* Console-font coordinates -> content-pixel hit rectangle (not HUD scale). */
void CTO_SetConsoleButton(int x, int y, int w, int h, float console_scale);

