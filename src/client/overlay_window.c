/* Shared Q2PRO-X top-level overlay chrome. */

#include "menu_colors.h"
#include "client.h"
#include "interface_font.h"
#include "overlay_window.h"

static qhandle_t ow_font_pic_ru;
static bool      ow_font_ru_tried;
static float     ow_text_alpha = 1.0f;

static int ow_cp_to_cp1251(uint32_t cp)
{
    if (cp == 0x0401) return 0xA8;
    if (cp == 0x0451) return 0xB8;
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);
    switch (cp) {
    case 0x2014: return 0x97; case 0x2013: return 0x96;
    case 0x00A7: return 0xA7; case 0x2026: return 0x85;
    case 0x2018: return 0x91; case 0x2019: return 0x92;
    case 0x201C: return 0x93; case 0x201D: return 0x94;
    case 0x201A: return 0x82; case 0x201E: return 0x84;
    case 0x00AB: return 0xAB; case 0x00BB: return 0xBB;
    case 0x2022: return 0x95; case 0x2020: return 0x86;
    case 0x2021: return 0x87; case 0x00A0: return 0xA0;
    case 0x00A9: return 0xA9; case 0x00AE: return 0xAE;
    case 0x00B0: return 0xB0; case 0x00B1: return 0xB1;
    case 0x00B5: return 0xB5; case 0x00B6: return 0xB6;
    case 0x00B7: return 0xB7; case 0x2116: return 0xB9;
    case 0x2030: return 0x89; case 0x2039: return 0x8B;
    case 0x203A: return 0x9B; case 0x20AC: return 0x88;
    case 0x2122: return 0x99; case 0x00A4: return 0xA4;
    case 0x00A6: return 0xA6; case 0x00AC: return 0xAC;
    case 0x00AD: return 0xAD;
    default: return 0;
    }
}

static void ow_ensure_font_ru(void)
{
    if (ow_font_ru_tried)
        return;
    ow_font_ru_tried = true;
    ow_font_pic_ru = R_RegisterFont("q2prox_console_font");
}

void OW_RegisterMedia(void)
{
    ow_font_ru_tried = false;
    ow_font_pic_ru = 0;
}

void OW_SetTextAlpha(float alpha)
{
    ow_text_alpha = Q_clipf(alpha, 0.0f, 1.0f);
}

void OW_SetColor(uint32_t color)
{
    R_SetColor(color);
    R_SetAlpha(ow_text_alpha);
}

int OW_GlyphCount(const char *s)
{
    int n = 0;
    const char *p = s;
    if (!p)
        return 0;
    while (*p) {
        if ((uint8_t)*p < 0x80)
            p++;
        else
            (void)UTF8_ReadCodePoint(&p);
        n++;
    }
    return n;
}

int OW_DrawGlyphs(int x, int y, int max_glyphs, const char *s,
                  int font_ascii)
{
    if (!s || !*s || max_glyphs <= 0)
        return x;
    ow_ensure_font_ru();
    bool modern = IFaceFont_BrowserEnabled();
    const char *p = s;
    int drawn = 0;
    while (*p && drawn < max_glyphs) {
        uint8_t c0 = (uint8_t)*p;
        if (c0 < 0x80) {
            if (modern)
                IFaceFont_DrawByteSized(x, y, c0, CONCHAR_WIDTH,
                                        CONCHAR_HEIGHT, font_ascii);
            else
                R_DrawChar(x, y, 0, c0, font_ascii);
            p++;
        } else {
            uint32_t cp = UTF8_ReadCodePoint(&p);
            int cell = ow_cp_to_cp1251(cp);
            if (!cell)
                cell = '?';
            if (modern) {
                IFaceFont_DrawByteSized(x, y, cell, CONCHAR_WIDTH,
                                        CONCHAR_HEIGHT, font_ascii);
            } else if (ow_font_pic_ru) {
                R_DrawChar(x, y, 0, cell, ow_font_pic_ru);
            } else {
                R_DrawChar(x, y, 0, c0, font_ascii);
            }
        }
        x += CONCHAR_WIDTH;
        drawn++;
    }
    return x;
}

void OW_DrawText(int x, int y, int max_w, const char *text,
                 uint32_t color, int font_ascii)
{
    int max_chars = max_w / CONCHAR_WIDTH;
    if (max_chars < 1)
        max_chars = 1;
    OW_SetColor(color);
    OW_DrawGlyphs(x, y, max_chars, text, font_ascii);
}

void OW_DrawTextCenter(int x, int y, int w, const char *text,
                       int font_ascii)
{
    if (!text || !*text)
        return;
    int glyphs = OW_GlyphCount(text);
    int text_w = glyphs * CONCHAR_WIDTH;
    OW_DrawGlyphs(x + (w - text_w) / 2, y, glyphs, text, font_ascii);
}

void OW_DrawTextWrap(int x, int y, int max_w, int max_h,
                     const char *text, uint32_t color, int font_ascii)
{
    const int ch = CONCHAR_HEIGHT;
    int max_chars = max_w / CONCHAR_WIDTH;
    if (max_chars < 1)
        max_chars = 1;
    int dy = y;
    const char *p = text;
    while (p && *p && dy + ch <= y + max_h) {
        const char *line_start = p;
        const char *q = p;
        int glyphs = 0, last_space_g = 0;
        const char *last_space_b = NULL;
        bool hit_nl = false;
        while (*q && glyphs < max_chars) {
            uint8_t c0 = (uint8_t)*q;
            if (c0 == '\n') {
                hit_nl = true;
                break;
            }
            if (c0 == ' ') {
                last_space_g = glyphs;
                last_space_b = q;
            }
            if (c0 < 0x80)
                q++;
            else
                (void)UTF8_ReadCodePoint(&q);
            glyphs++;
        }
        int chunk_g = glyphs;
        const char *chunk_end = q;
        if (!hit_nl && *q && last_space_b) {
            chunk_g = last_space_g;
            chunk_end = last_space_b;
        }
        OW_SetColor(color);
        OW_DrawGlyphs(x, dy, chunk_g, line_start, font_ascii);
        dy += ch + 2;
        p = chunk_end;
        if (p && *p == ' ')
            p++;
        if (p && *p == '\n')
            p++;
    }
}

void OW_DrawGearIcon(int x, int y, int w, int h, uint32_t color)
{
    int size = min(w, h) - 6;
    if (size < 7) size = min(w, h) - 2;
    if (size < 5) return;
    int gx = x + (w - size) / 2, gy = y + (h - size) / 2;
    int tooth = max(1, size / 5), core = max(2, size / 3);
    int cx = gx + (size - core) / 2, cy = gy + (size - core) / 2;
    R_DrawFill32(cx, gy, core, tooth, color);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, cy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, color);
    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2,
                 tooth, tooth, color);
    R_DrawFill32(cx, cy, core, core, color);
}

void OW_DrawWindowFrame(int x, int y, int w, int h, uint8_t alpha)
{
    R_DrawFill32(x, y, w, h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 10, 15, alpha)));
    R_DrawFill32(x, y, w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, alpha)));
    R_DrawFill32(x, y + h - 1, w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, alpha)));
    R_DrawFill32(x, y, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, alpha)));
    R_DrawFill32(x + w - 1, y, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, alpha)));
    R_DrawFill32(x + 1, y + 1, w - 2, OW_HEADER_H,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, alpha)));
}

void OW_DrawResizeGrip(int x, int y, int w, int h, uint8_t alpha)
{
    int gx = x + w - OW_GRIP_SIZE, gy = y + h - OW_GRIP_SIZE;
    uint32_t color = MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(60, 60, 80, alpha));
    R_DrawFill32(gx + 8, gy + 8, 3, 3, color);
    R_DrawFill32(gx + 4, gy + 8, 3, 3, color);
    R_DrawFill32(gx + 8, gy + 4, 3, 3, color);
    R_DrawFill32(gx,     gy + 8, 3, 3, color);
    R_DrawFill32(gx + 8, gy,     3, 3, color);
    R_DrawFill32(gx + 4, gy + 4, 3, 3, color);
}

