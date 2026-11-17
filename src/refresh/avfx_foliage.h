/* Q2PRO-X resident foliage renderer. GPL-2.0-or-later. */
#pragma once
void R_AvfxFoliage_Draw(bool reflected);
void R_AvfxFoliage_Shutdown(void);
bool R_AvfxFoliage_Prewarm(void);
bool R_AvfxFoliage_ShadowWanted(void);
bool R_AvfxFoliage_DrawWanted(void);
