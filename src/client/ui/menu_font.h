/*
Copyright (C) 2026 Q2PRO-X contributors

Q2PRO-X 2026-04-26: menu-only TTF-backed text renderer.

Public API for src/client/ui/menu_font.c.  Provides smooth, proportional
menu text from the Jost Medieval atlas, separate from the legacy
R_DrawChar / conchars 8x8 grid.  Cursor / slider / control glyphs still
go through the legacy path.
*/

#ifndef Q2PROX_MENU_FONT_H
#define Q2PROX_MENU_FONT_H

#include <stdbool.h>

// Q2PRO-X 1.5: one laid-out glyph, exactly as the draw path emits it.
// (x, y, w, h) is the logical-pixel destination rect; (s1, t1, s2, t2) is the
// normalized sub-rect inside the Jost atlas returned by UI_MenuFont_Atlas().
typedef struct {
    float x, y, w, h;
    float s1, t1, s2, t2;
} menu_font_layout_glyph_t;

typedef struct {
    float x, y, w, h;
} menu_font_layout_bound_t;

// Initialize lazy atlas + cvar.  Safe to call multiple times.
unsigned UI_MenuFont_Revision(void);
bool UI_MenuFont_OwnsCvar(const cvar_t *var);
void UI_MenuFont_Init(void);

// Drop GPU-side handles (vid_restart).  Re-resolved on next draw.
void UI_MenuFont_Restart(void);

// True iff the Jost atlas is registered AND cl_menu_font_mode != 0.
// Callers use this to gate "use modern path or fall back to legacy".
bool UI_MenuFont_Enabled(void);

// Logical pixel height of one menu text line.  Independent of `uis.scale`.
int UI_MenuFont_LineHeight(void);

// Pixel width of `utf8` rendered through the menu font.  Returns 0 for
// NULL / empty string.  Skips invalid UTF-8 silently (treated as zero-
// width).  No `uis.scale` applied — caller stays in logical menu pixels
// like every other menu.c position.
int UI_MenuFont_TextWidth(const char *utf8);
int UI_MenuFont_TextWidthScale(const char *utf8, float scale_mul);

// Draw `utf8` at logical pixel position (x, y) using the menu font.
// y is the TOP of the text row (consistent with legacy UI_DrawString
// where y is top-of-cell).  flags is the standard menu draw flags
// (UI_LEFT/CENTER/RIGHT alignment, UI_ALTCOLOR, UI_DROPSHADOW).  Color
// comes from R_SetColor at the call site -- this function does NOT mutate
// glyph indices for UI_ALTCOLOR (unlike legacy R_DrawChar).
void UI_DrawMenuText(int x, int y, int flags, const char *utf8);
void UI_DrawMenuTextScale(int x, int y, int flags, const char *utf8,
                          float scale_mul);

// Lay `utf8` out exactly as UI_DrawMenuTextScale would and hand the caller the
// resulting glyph rectangles instead of drawing them.  Writes at most
// `max_glyphs` entries and returns how many were written; `bound` (optional)
// receives the union of ALL laid-out glyphs, including any past the cap.
// Returns 0 when the modern font is unavailable — the legacy conchars path has
// no atlas geometry to report, and a caller that lights letters must then draw
// nothing rather than guess.
int UI_MenuFont_LayoutScale(int x, int y, int flags, const char *utf8,
                            float scale_mul,
                            menu_font_layout_glyph_t *out, int max_glyphs,
                            menu_font_layout_bound_t *bound);

// Atlas handle the layout rects refer to, or 0 when the modern font is off.
qhandle_t UI_MenuFont_Atlas(void);

// Logical-pixel y delta to add to a row's `item->y` when drawing legacy
// 8-px control glyphs (cursor `▶`, slider parts 0x80-0x83) so they sit
// vertically centered in the taller Jost menu row.  Returns 0 in legacy
// mode (where row height = CONCHAR_HEIGHT).
int UI_MenuRowCursorYOffset(void);

// Logical-pixel height of a single menu row including spacing slack.
// Used by row-highlight and status-line layout.  In Jost mode this is
// the Jost line height; legacy returns CONCHAR_HEIGHT.
int UI_MenuRowHeight(void);

#endif // Q2PROX_MENU_FONT_H
