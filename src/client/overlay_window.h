/* Shared Q2PRO-X top-level overlay chrome. */
#pragma once

#define OW_HEADER_H  (CONCHAR_HEIGHT + 4)
#define OW_GRIP_SIZE 12

void OW_RegisterMedia(void);
void OW_SetTextAlpha(float alpha);
void OW_SetColor(uint32_t color);
int  OW_GlyphCount(const char *text);
int  OW_DrawGlyphs(int x, int y, int max_glyphs, const char *text,
                   int font_ascii);
void OW_DrawText(int x, int y, int max_w, const char *text,
                 uint32_t color, int font_ascii);
void OW_DrawTextCenter(int x, int y, int w, const char *text,
                       int font_ascii);
void OW_DrawTextWrap(int x, int y, int max_w, int max_h,
                     const char *text, uint32_t color, int font_ascii);
void OW_DrawGearIcon(int x, int y, int w, int h, uint32_t color);
void OW_DrawWindowFrame(int x, int y, int w, int h, uint8_t alpha);
void OW_DrawResizeGrip(int x, int y, int w, int h, uint8_t alpha);

