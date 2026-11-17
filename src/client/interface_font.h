/*
Q2PRO-X 2026-04-28: Iskra Cyrillic font for browser/UI-chrome and
HUD/local-overlay surfaces.  Public API for src/client/interface_font.c.

Design: fixed-cell rendering — selection / copy / column math stays
cell-based; visual quality improves through better outline glyphs and
AA from the source OTF.

Two independent toggles so regressions can be isolated:

  cl_browser_font_mode — browser / UI chrome typography.  Wired:
                         server browser, cvar browser, demo browser,
                         demo player overlay chrome (button labels,
                         popups, timeline labels), modhelp local UI
                         (title, search prompt, badges, scroll
                         arrows, Cancel / Execute / Confirm).
                         Raw byte streams (demo filenames,
                         demo-recorded player names)
                         stay on the legacy R_DrawString path.

  cl_hud_font_mode     — HUD / local-overlay typography.  Wired
                         trusted surfaces: net autoport indicator,
                         demo item timer screen labels, demo
                         analytics overview panel, screen.c local
                         labels (demo bar progress + time stamp,
                         LAGHAX overlay rows + pred:/phys: extra
                         lines), OpenTDM team HUD trusted chrome
                         (title, column headers, "(no teammates)"
                         empty-state, internally-formatted HP / AR /
                         PA / AGE numerics).  Server-supplied
                         layout / configstring / centerprint / chat /
                         scoreboard names + MVD raw bytes stay on
                         the legacy / SCR_DrawStringDual UTF-8
                         safety paths — never blindly rerendered
                         through Iskra.
*/

#ifndef Q2PROX_INTERFACE_FONT_H
#define Q2PROX_INTERFACE_FONT_H

#include <stdbool.h>
#include "shared/shared.h"

void IFaceFont_Init(void);
void IFaceFont_VidRestart(void);

bool IFaceFont_BrowserEnabled(void);
bool IFaceFont_HudEnabled(void);

// Default cell size used by surfaces that don't override.  Currently
// CONCHAR_WIDTH x CONCHAR_HEIGHT (8x8).  Per-surface callers pass their
// own out_w/out_h to *Sized variants (e.g. cvar browser uses 12x16).
int  IFaceFont_CellW(void);
int  IFaceFont_CellH(void);

// Draw one CP1251 byte at logical (x, y) into a `out_w`x`out_h` cell.
// Returns the x advance (== out_w on success, falls back through
// `fallback_font` at the same cell stride if the atlas is missing).
int  IFaceFont_DrawByteSized(int x, int y, int byte, int out_w, int out_h,
                             qhandle_t fallback_font);

// Convenience — draws at IFaceFont_CellW() x IFaceFont_CellH() (8x8).
int  IFaceFont_DrawByte(int x, int y, int byte, qhandle_t fallback_font);

/* Byte-exact Quake server data, NOT UTF-8/CP1251. Modern letters use the
 * browser face; high-bit letters retain the alternate white color bank,
 * non-text atlas symbols retain their original glyph. One byte = one cell. */
int IFaceFont_DrawQuakeString(int x, int y, int flags, size_t maxlen, const char *text,
                            qhandle_t fallback_font);

// Draw a UTF-8 string at logical (x, y), one cell per UTF-8 codepoint,
// at the requested cell size.  Returns the x past the last drawn cell.
// `len` is BYTE length (UTF-8 is decoded internally).  Falls back to
// R_DrawString through `fallback_font` at CONCHAR_WIDTH stride when
// modern path is disabled.
int  IFaceFont_DrawStringSized(int x, int y, int flags, size_t len,
                               const char *utf8, int out_w, int out_h,
                               qhandle_t fallback_font);

// Convenience — draws at IFaceFont_CellW() x IFaceFont_CellH() (8x8).
int  IFaceFont_DrawString(int x, int y, int flags, size_t len,
                          const char *utf8, qhandle_t fallback_font);

/* Explicit role: HUD changes cannot recolor/reload the browser font. */
int IFaceFont_DrawHudStringSized(int x, int y, int flags, size_t len,
                               const char *s, int w, int h, qhandle_t font);
int IFaceFont_DrawHudString(int x, int y, int flags, size_t len,
                          const char *s, qhandle_t font);

/* Fixed-cell bundled/native backend for independently owned UI contexts. */
int IFaceFont_DrawRoleByte(int role,int x,int y,int code,int w,int h,qhandle_t font);
#endif
