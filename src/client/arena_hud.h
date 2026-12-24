#pragma once
#include "client.h"

typedef enum {
    AH_SPEED, AH_VITALS, AH_ROUTE, AH_LATENCY, AH_FEED, AH_LAGHAX, AH_TIMERS,
    AH_STATUS, AH_LOADOUT, AH_COUNT,
    // Picker-only targets. Keep the saved layout indices above stable.
    AH_DRAW_TEXT=AH_COUNT, AH_LAGGRAPH, AH_TEAM, AH_PERF, AH_NETWORK,
    AH_MOD_HUD, AH_MOD_SCORE, AH_PICKUP, AH_TRAINING, AH_AUTOPORT,
    AH_DEMOBAR, AH_PLAYER, AH_ANALYTICS, AH_DEMO_TIMERS, AH_CHAT,
    AH_DEATH, AH_DIAGNOSTICS, AH_RECORDED_TRAINING,
    AH_LATENCY_TDM, AH_LATENCY_FFA, AH_LATENCY_TDM_X, AH_FIGHT, AH_KIND_COUNT
} arena_widget_t;
void AH_Init(void);
void AH_Shutdown(void);
void AH_Clear(void);
void AH_Frame(void);
void AH_BeginDraw(void);
void AH_FitTimerStrip(int w,int h,int pw,int ph,int *x,int *y);
// Actual painted bounds, in the drawing pass's logical coordinates or
// raw window pixels (including overlays in the pillarbox margins).
bool AH_Picking(void);
void AH_PickBox(arena_widget_t kind,vrect_t r,int width,int height);
void AH_PickWindow(arena_widget_t kind,vrect_t r);
void SCR_PickModHud(bool score,vrect_t r);
void AH_PickText(vrect_t rect, bool timer);
int AH_PickCount(void);
arena_widget_t AH_PickKind(int id);
bool AH_PickRect(int id,int width,int height,vrect_t *out);
bool AH_PanelRect(int id,int width,int height,vrect_t *out);
void AH_Draw(int w, int h, qhandle_t font, bool status, int footer);
void SCR_DrawArenaMenuLayer(float menu_scale, int status_height);
void AH_Inventory(void);
void AH_Drop(const char *item);
void AH_RegisterMedia(void);
bool AH_ReplacesStatus(void);
bool AH_ReplacesStat(int stat);
bool AH_OwnsMatchStat(int stat);
bool AH_OwnsFollowLayout(void);
bool AH_DrawPickup(int w, int h, qhandle_t icon, const char *name);
bool SCR_ArenaRussian(void);
int SCR_ArenaLabel(int x,int y,int cw,int ch,const char *s,bool classic,uint32_t color);
bool AH_LoadoutActive(void);
bool AH_Position(arena_widget_t id, int w, int h, int pw, int ph, int *x, int *y);
bool AH_Editing(void);
void AH_EditMouse(int cx, int cy);
void AH_EditKey(int key, bool down, bool inside);
void AH_EditClose(void);
void AH_EditDraw(qhandle_t font);
int LiveIT_ModColumnWidth(int width, int height);
