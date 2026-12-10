/* Local presentation of server-confirmed personal obituaries. */
#pragma once

bool CL_PresentationOpponents(int me, int other);
void FragFeed_Init(void);
void FragFeed_Shutdown(void);
void FragFeed_Clear(void);
void FragFeed_OnServerStatus(const netadr_t *from, const char *info);
void FragFeed_BeginPrint(int level, const char *text);
void FragFeed_EndPrint(void);
bool FragFeed_HighlightByte(size_t offset);
uint32_t FragFeed_NameColor(void);
void FragFeed_Frame(void);
void FragFeed_Draw(int width, int height, float hud_scale,
                   float alpha, bool preview);
