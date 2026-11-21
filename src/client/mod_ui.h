#pragma once
#include "shared/shared.h"
void ModUI_Init(void);
void ModUI_Reset(void);
void ModUI_LayoutReceived(void);
bool ModUI_Interactive(void);
void ModUI_UpdateInput(void);
bool ModUI_KeyEvent(unsigned key, bool down);
void ModUI_MouseEvent(int x, int y);
bool ModUI_DrawMenu(int w, int h, qhandle_t font,float restore_scale);
bool ModUI_DrawScoreboard(const char *layout,int w,int h,qhandle_t font);
void ModUI_Surface(int surface); /* 0=off, 1=score/layout, 2=statusbar/center */
/* Layout xr/xl/xv selects the edge of a legacy text field. Explicit
 * rstring/cstring alignment still takes precedence. No coordinate rewrite. */
void ModUI_TextAnchor(bool right);
void ModUI_TextBreak(void); /* A picture separates independent text fields. */
bool ModUI_Styled(void);
float ModUI_HudScale(void); /* Master-gated zoom; 1 preserves current HUD. */
float ModUI_FittedHudScale(int width, int height);
/* Measure through the real layout parser, paint one panel, then draw content. */
bool ModUI_BeginPanel(void);
void ModUI_PanelRect(int x,int y,int w,int h);
void ModUI_EndPanel(int w,int h);
int ModUI_DrawText(int x,int y,int flags,const char *text,int cw,int ch,qhandle_t font);
bool ModUI_SettingAvailable(const char *name);
bool ModUI_PageAvailable(const char *name);

void ModUI_ExplicitColor(bool explicit_color);
void ModUI_DrawPreview(const char *menu,int w,int y,qhandle_t font);

void ModUI_PlayerRow(int client);
