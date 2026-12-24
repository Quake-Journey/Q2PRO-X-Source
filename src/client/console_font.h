/*
Q2PRO-X 2026-04-26: console TTF-backed text renderer (San Francisco
UI Text), also used by personal frag notifications. Public font API — separate from the
Jost menu renderer and from the shared interface (Iskra) renderer.

v3 design (2026-04-26 readability iteration): fixed 8x12 logical cell
(history: 8x8 drop-in v1 unreadable → 10x16 v2 → 8x14 v3a → 8x12 v3
final).  Atlas baked at 16x24 source pixels per cell so the LANCZOS
downsample to 8x12 stays sharp; aspect-matched 1:1.5 source-to-output
keeps glyphs un-stretched.  At 1920 px presentation width column count
is 238 (legacy parity).

console.c MUST use Con_FontW()/Con_FontH() for column count, scrollback
row pitch, prompt x, version/clock x, download bar y, and notify row
pitch.  Otherwise text overlaps and scrollback collapses.

con_draw_input_field() in console.c (NOT IF_Draw in field.c) advances
the cursor at Con_FontW() so the blinking cursor lands on the correct
character in modern mode.  IF_Draw remains untouched at CONCHAR_WIDTH
stride for non-console callers.
*/

#ifndef Q2PROX_CONSOLE_FONT_H
#define Q2PROX_CONSOLE_FONT_H

#include <stdbool.h>

void ConFont_Init(void);
void ConFont_VidRestart(void);
bool ConFont_ModernEnabled(void);

// Logical pixel width / height of one console cell.  Use these instead of
// CONCHAR_WIDTH / CONCHAR_HEIGHT inside console layout math.
int Con_FontW(void);
int Con_FontH(void);

// Draw one byte at logical pixel (x, y) using the modern San Francisco
// atlas.  Returns the x advance (always = Con_FontW() in phase 1).
// Returns -1 if the modern path is disabled / atlas missing — caller
// must fall back to R_DrawChar. ALT/XOR select the green text style without
// changing glyph metrics or the surrounding run's tint/alpha.
int  Con_FontDrawByte(int x, int y, int flags, int byte);
void Con_DrawHintGlyph(float x, float y, int code, int w, int h);

// Render a NUL-terminated string without adding it to console history.
// Uses the console's UTF-8/Quake-byte decoder, current font, fallback and bold
// style. Returns the ending x coordinate; height/advance use Con_FontH/W.
// Implemented by console.c, which owns both legacy font handles.
int Con_DrawText(int x, int y, int flags, const char *text);

#endif
