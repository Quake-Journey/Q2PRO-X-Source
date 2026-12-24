/*
Q2PRO-X 2026-04-26: console TTF-backed text renderer.

Renders console scrollback / notify / prompt text through the
San Francisco UI Text atlas (`pics/q2prox_console_sf_regular.png`)
with a fixed 8x12 logical cell.  Same generator pipeline as the Jost
variant (also kept on disk) — only the TTF source and atlas filename
differ; cell math, anchor logic, synthetic-bold stroke are identical.
Sits alongside (not on top of) the legacy R_DrawChar / conchars path
— when `cl_console_font_mode = 0` Con_FontDrawByte returns -1 so
console.c falls back cleanly.

Glyph routing: console.c already attaches a CON_GLYPH_CP1251 flag per
byte at write time, but the SF atlas already holds CP1251 Cyrillic
in the 0x80-0xFF half (single-atlas dual-script).  Modern path can
therefore sample by raw byte index regardless of the CP1251 flag —
the byte is the index.

History: 2026-04-26 v1 shipped SF at 8x8 (unreadable downsample);
v2 bumped to 10x16; v3 tightened to 8x12 with baseline-anchored
glyphs + synthetic bold; v3-jost tried Jost Medieval Bold for menu
parity.  Currently wired to SF v3 for PO comparison; the Jost atlas
is still in pics/ next to it for hot-swap.

License: source TTF is © 2015 Apple Inc., All rights reserved (see
Fonts/SF_UI_Text/COPYRIGHT.txt).  Treat the bundled TTF and generated
PNG/inc as PO-licensed for internal use.
*/

#include "client.h"
#include "common/cvar.h"
#include "refresh/refresh.h"
#include "console_font.h"
#include "custom_font.h"

#include "console_font_sf.inc"

#define SF_ATLAS_NAME    "q2prox_console_sf_regular"

/* Output cell — 8x12 logical pixels, propagated through console.c via
 * Con_FontW()/Con_FontH().  Column count matches legacy 8-px conchars
 * at 1920px (238 cols) so layout density is unchanged from stock
 * Quake. */
#define SF_OUT_W   CONSOLE_SF_OUT_W
#define SF_OUT_H   CONSOLE_SF_OUT_H

static cvar_t   *cl_console_font_mode;
static qhandle_t sf_atlas;
static bool      sf_tried;
static bool      sf_warned;

/* CRITICAL: ensure_atlas() is the ONLY function that touches the
 * refresh layer.  Con_FontW / Con_FontH / ConFont_ModernEnabled must
 * stay safe to call before refresh is initialized — Con_CheckResize
 * runs during early startup and crashes the process if R_RegisterPic
 * fires before the refresh registry is built. */
static qhandle_t ensure_atlas(void)
{
    if (!sf_tried) {
        sf_tried = true;
        sf_atlas = R_RegisterPic(SF_ATLAS_NAME);
        if (!sf_atlas && !sf_warned) {
            sf_warned = true;
            Com_WPrintf("Q2PRO-X console font: failed to register %s — "
                        "falling back to legacy conchars.\n", SF_ATLAS_NAME);
        }
    }
    return sf_atlas;
}

void ConFont_Init(void)
{
    CustomFont_Init();
    CustomFont_Bind(CUSTOM_FONT_SUGGESTIONS, "cl_suggestions_font");
    if (!cl_console_font_mode)
        cl_console_font_mode = Cvar_Get("cl_console_font_mode", "1",
                                        CVAR_ARCHIVE);
}

void ConFont_VidRestart(void)
{
    CustomFont_VidRestart();
    sf_tried = false;
    sf_warned = false;
    sf_atlas = 0;
}

/* Cvar-only check.  Safe at any phase — never touches refresh. */
bool ConFont_ModernEnabled(void)
{
    if (!cl_console_font_mode || !cl_console_font_mode->integer)
        return false;
    return true;
}

int Con_FontW(void)
{
    return ConFont_ModernEnabled() ? SF_OUT_W : CONCHAR_WIDTH;
}

int Con_FontH(void)
{
    return ConFont_ModernEnabled() ? SF_OUT_H : CONCHAR_HEIGHT;
}

// Independent of cl_console_font_mode. Use the same bundled CP1251 atlas
// when a custom family/file is not selected or cannot provide the glyph.
void Con_DrawHintGlyph(float x, float y, int code, int w, int h)
{
    if (code <= 32 || code == 127) return;
    if (CustomFont_DrawByte(CUSTOM_FONT_SUGGESTIONS, x, y, code, w, h)) return;
    qhandle_t atlas = ensure_atlas();
    if (!atlas) return;
    float u = (code & 15) / 16.0f, v = ((code >> 4) & 15) / 16.0f;
    R_DrawStretchPicUV(x, y, w, h, u, v, u + 1.0f/16, v + 1.0f/16, atlas);
}

int Con_FontDrawByte(int x, int y, int flags, int byte)
{
    if (!ConFont_ModernEnabled())
        return -1;
    qhandle_t atlas = ensure_atlas();
    if (!atlas)
        return -1;

    int b = byte & 0xFF;
    int col = b & 0x0F;
    int row = b >> 4;
    float aw = (float)CONSOLE_SF_ATLAS_W;
    float ah = (float)CONSOLE_SF_ATLAS_H;
    float s1 = (float)(col * CONSOLE_SF_CELL_W) / aw;
    float t1 = (float)(row * CONSOLE_SF_CELL_H) / ah;
    float s2 = (float)((col + 1) * CONSOLE_SF_CELL_W) / aw;
    float t2 = (float)((row + 1) * CONSOLE_SF_CELL_H) / ah;
    /* ALT is a text style, not a second font. Use the same glyph metrics for
     * English and decoded Cyrillic, including mixed chat. Preserve the run's
     * alpha and restore its tint so a raw green prefix cannot recolor its tail. */
    color_t saved = { .u32 = R_GetColor() };
    bool alternate = !(flags & UI_IGNORECOLOR) &&
                     (!!(flags & UI_ALTCOLOR) != !!(flags & UI_XORCOLOR));
    if (alternate) {
        color_t tint = { .u32 = colorTable[COLOR_GREEN] };
        tint.u8[3] = saved.u8[3];
        R_SetColor(tint.u32);
    }
    if (CustomFont_DrawByte(CUSTOM_FONT_CONSOLE, x, y, b, SF_OUT_W, SF_OUT_H)) {
        if (flags & UI_CONSOLE_BOLD)
            CustomFont_DrawByte(CUSTOM_FONT_CONSOLE, x + .5f, y, b, SF_OUT_W, SF_OUT_H);
    } else {
    R_DrawStretchPicUV((float)x, (float)y, (float)SF_OUT_W, (float)SF_OUT_H,
                       s1, t1, s2, t2, atlas);
    /* Console-local synthetic weight: identical atlas and baseline for both
     * alphabets, no extra advance or vertical scale, no additional font file. */
    if (flags & UI_CONSOLE_BOLD)
        R_DrawStretchPicUV((float)x + 0.5f, (float)y, (float)SF_OUT_W, (float)SF_OUT_H,
                           s1, t1, s2, t2, atlas);
    }
    if (alternate)
        R_SetColor(saved.u32);
    return SF_OUT_W;
}
