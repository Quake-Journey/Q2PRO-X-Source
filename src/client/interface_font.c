/*
Q2PRO-X 2026-04-26: Iskra Cyrillic font for browsers + HUD.

Renders trusted browser chrome and HUD strings through the dual
Iskra atlas pair:
  - `pics/q2prox_interface_iskra_square.png` — 12x12 source cells,
    drawn at 8x8 output (server browser, demo browser at native zoom).
  - `pics/q2prox_interface_iskra_tall.png`   — 16x20 source cells,
    drawn at 12x16 output (cvar browser).
IFaceFont_DrawByteSized picks atlas via output-aspect comparison,
preserving the cell-based selection / copy / column contracts each
browser was built around.

Two cvars (both default 1):
  cl_browser_font_mode — browser/UI chrome typography. Consumed by:
                           - server browser chrome (sb_draw_chrome_glyphs)
                           - cvar browser cell draw (cb_draw_string)
                           - demo browser cell draw (db_draw_glyphs)
                           - demo player overlay chrome (dp_draw_text)
                           - modhelp local UI (mh_draw_text)
  cl_hud_font_mode     — HUD/local-overlay typography. Consumed by:
                           - net autoport indicator
                           - demo item timer screen labels
                           - demo analytics overview panel
                           - screen.c trusted local labels
                             (demo bar progress + time, LAGHAX overlay
                             rows + pred:/phys: extra-line stats)
                           - OpenTDM team HUD trusted chrome
                             (title, column headers, "(no teammates)",
                             internally-formatted numeric stats)

Server-browser data uses a separate byte-exact Quake adapter: chosen
letters, original atlas symbols, no UTF-8/CP1251 guessing. In-game
configstrings, scoreboard rows, raw demo bytes and server layouts keep
their existing paths.

Atlas-load failure on either path silently falls back to legacy.

License: source OTF is © 2011 Tom Grace, All rights reserved (see
Fonts/Iskra_Cyrillic/COPYRIGHT.txt).  Treat the bundled OTF and
generated PNG/inc as PO-licensed for internal use.
*/

#include <stdint.h>
#include "client.h"
#include "common/cvar.h"
#include "common/common.h"
#include "refresh/refresh.h"
#include "interface_font.h"
#include "custom_font.h"

#include "interface_font_iskra.inc"

/* v3 (2026-04-26): dual atlas keyed on output cell aspect.  Phase 2
 * shipped a single 32x32 source atlas which downsampled fine to 8x8
 * (sb / db) but produced visible vertical stretch on cvar browser at
 * 12x16 (32:32 source → 12:16 output → glyphs ~33% taller-than-wide).
 *
 * Square atlas: 24x24 source cells, drawn at 8x8 (3x downsample).
 * Tall   atlas: 24x32 source cells, drawn at 12x16 (2x downsample).
 *
 * IFaceFont_DrawByteSized picks by aspect — out_h > out_w * 1.25 maps
 * to the tall atlas.  Both atlases share generator settings: tight
 * SRC_PT, anchor='ls' baseline lock, STROKE_WIDTH=0 natural weight. */
#define ISKRA_SQUARE_NAME   "q2prox_interface_iskra_square"
#define ISKRA_TALL_NAME     "q2prox_interface_iskra_tall"

/* Default cell size for the convenience IFaceFont_DrawByte / DrawString
 * wrappers.  Most callers go through *Sized. */
#define IFACE_OUT_W  8
#define IFACE_OUT_H  8

static cvar_t   *cl_browser_font_mode;
static cvar_t   *cl_hud_font_mode;
static qhandle_t iskra_square_atlas;
static qhandle_t iskra_tall_atlas;
static bool      iskra_tried;
static bool      iskra_square_warned;
static bool      iskra_tall_warned;

static qhandle_t ensure_square(void)
{
    if (!iskra_tried) {
        iskra_tried = true;
        iskra_square_atlas = R_RegisterPic(ISKRA_SQUARE_NAME);
        iskra_tall_atlas   = R_RegisterPic(ISKRA_TALL_NAME);
        if (!iskra_square_atlas && !iskra_square_warned) {
            iskra_square_warned = true;
            Com_WPrintf("Q2PRO-X interface font: failed to register %s — "
                        "falling back to legacy.\n", ISKRA_SQUARE_NAME);
        }
        if (!iskra_tall_atlas && !iskra_tall_warned) {
            iskra_tall_warned = true;
            Com_WPrintf("Q2PRO-X interface font: failed to register %s — "
                        "falling back to legacy.\n", ISKRA_TALL_NAME);
        }
    }
    return iskra_square_atlas;
}

static qhandle_t ensure_tall(void)
{
    ensure_square();    /* one-shot warmup loads both */
    return iskra_tall_atlas;
}

void IFaceFont_Init(void)
{
    CustomFont_Init();
    if (!cl_browser_font_mode)
        cl_browser_font_mode = Cvar_Get("cl_browser_font_mode", "1",
                                        CVAR_ARCHIVE);
    if (!cl_hud_font_mode)
        cl_hud_font_mode = Cvar_Get("cl_hud_font_mode", "1",
                                    CVAR_ARCHIVE);
}

void IFaceFont_VidRestart(void)
{
    CustomFont_VidRestart();
    iskra_tried = false;
    iskra_square_warned = false;
    iskra_tall_warned = false;
    iskra_square_atlas = 0;
    iskra_tall_atlas = 0;
}

/* Cvar-only checks.  Safe before refresh init (atlas probing happens
 * lazily inside the actual draw path).  Same defensive split as
 * console_font.c::ConFont_ModernEnabled. */
bool IFaceFont_BrowserEnabled(void)
{
    if (!cl_browser_font_mode || !cl_browser_font_mode->integer)
        return false;
    return true;
}

bool IFaceFont_HudEnabled(void)
{
    if (!cl_hud_font_mode || !cl_hud_font_mode->integer)
        return false;
    return true;
}

int IFaceFont_CellW(void)
{
    return IFACE_OUT_W;
}

int IFaceFont_CellH(void)
{
    return IFACE_OUT_H;
}

static int draw_byte(custom_font_role_t role, int x, int y, int byte, int out_w, int out_h,
                            qhandle_t fallback_font)
{
    if (CustomFont_DrawByte(role, x, y, byte, out_w, out_h)) return out_w;
    /* Pick atlas by aspect: tall when out_h > out_w * 1.25, else square.
     * 12x16 cvar browser → 16/12 = 1.33 → tall.
     * 8x8 sb/db / 16x16 zoomed db → 1.0 → square.
     * 12x14 / 16x16 → 1.0-1.17 → square (close enough that glyph
     *                              squash is not noticeable). */
    bool want_tall = (out_h > out_w * 5 / 4);
    qhandle_t atlas;
    int cell_w, cell_h, atlas_w, atlas_h;
    if (want_tall) {
        atlas = ensure_tall();
        if (!atlas) atlas = ensure_square();   /* fallback */
        if (atlas == iskra_tall_atlas) {
            cell_w  = IFACE_ISKRA_TALL_CELL_W;
            cell_h  = IFACE_ISKRA_TALL_CELL_H;
            atlas_w = IFACE_ISKRA_TALL_ATLAS_W;
            atlas_h = IFACE_ISKRA_TALL_ATLAS_H;
        } else {
            cell_w  = IFACE_ISKRA_SQUARE_CELL_W;
            cell_h  = IFACE_ISKRA_SQUARE_CELL_H;
            atlas_w = IFACE_ISKRA_SQUARE_ATLAS_W;
            atlas_h = IFACE_ISKRA_SQUARE_ATLAS_H;
        }
    } else {
        atlas = ensure_square();
        cell_w  = IFACE_ISKRA_SQUARE_CELL_W;
        cell_h  = IFACE_ISKRA_SQUARE_CELL_H;
        atlas_w = IFACE_ISKRA_SQUARE_ATLAS_W;
        atlas_h = IFACE_ISKRA_SQUARE_ATLAS_H;
    }
    if (!atlas) {
        if (role==CUSTOM_FONT_LOADOUT)
            R_DrawCharStretch(x,y,out_w,out_h,0,byte,fallback_font);
        else
            R_DrawChar(x, y, 0, byte, fallback_font);
        return out_w;
    }
    int b = byte & 0xFF;
    int col = b & 0x0F;
    int row = b >> 4;
    float aw = (float)atlas_w;
    float ah = (float)atlas_h;
    float s1 = (float)(col * cell_w) / aw;
    float t1 = (float)(row * cell_h) / ah;
    float s2 = (float)((col + 1) * cell_w) / aw;
    float t2 = (float)((row + 1) * cell_h) / ah;
    R_DrawStretchPicUV((float)x, (float)y, (float)out_w, (float)out_h,
                       s1, t1, s2, t2, atlas);
    return out_w;
}

int IFaceFont_DrawByteSized(int x, int y, int byte, int out_w, int out_h, qhandle_t font)
{
    return draw_byte(CUSTOM_FONT_BROWSER, x, y, byte, out_w, out_h, font);
}

int IFaceFont_DrawRoleByte(int role,int x,int y,int code,int w,int h,qhandle_t font)
{
    return draw_byte((custom_font_role_t)role,x,y,code,w,h,font);
}

int IFaceFont_DrawByte(int x, int y, int byte, qhandle_t fallback_font)
{
    return IFaceFont_DrawByteSized(x, y, byte, IFACE_OUT_W, IFACE_OUT_H,
                                   fallback_font);
}

int IFaceFont_DrawQuakeString(int x, int y, int flags, size_t maxlen, const char *text,
                            qhandle_t fallback_font)
{
    if (!text) return x;
    if (!IFaceFont_BrowserEnabled())
        return R_DrawString(x, y, flags, maxlen, text, fallback_font);
    uint32_t color = R_GetColor();
    while (maxlen-- && *text) {
        unsigned c = (byte)*text++;
        unsigned letter = c & 127;
        if (letter >= 32 && letter < 127) {
            /* R_DrawString's upper atlas half uses white RGB and current
             * alpha. Do not reinterpret Quake's high-bit ASCII as Cyrillic. */
            if ((c & 128) && !(flags & UI_IGNORECOLOR))
                R_SetColor((color & MakeColor(0, 0, 0, 255)) | (U32_WHITE & ~MakeColor(0, 0, 0, 255)));
            IFaceFont_DrawByteSized(x, y, letter, IFACE_OUT_W, IFACE_OUT_H, fallback_font);
            if (c & 128) R_SetColor(color);
        } else {
            R_DrawChar(x, y, flags, c, fallback_font);
        }
        x += IFACE_OUT_W;
    }
    return x;
}

/* UTF-8 -> CP1251 byte (best-effort).  Returns 0 if the codepoint can't
 * be represented; caller draws '?' fallback. */
static int cp1251_from_codepoint(uint32_t cp)
{
    if (cp < 0x80) return (int)cp;
    /* Standard Cyrillic block. */
    if (cp >= 0x0410 && cp <= 0x044F) return (int)(cp - 0x0410 + 0xC0);
    if (cp == 0x0401) return 0xA8;   // Ё
    if (cp == 0x0451) return 0xB8;   // ё
    /* Common typography. */
    switch (cp) {
        case 0x2014: return 0x97;    // —
        case 0x2013: return 0x96;    // –
        case 0x2026: return 0x85;    // …
        case 0x00AB: return 0xAB;    // «
        case 0x00BB: return 0xBB;    // »
        case 0x2116: return 0xB9;    // №
        case 0x00B0: return 0xB0;    // °
        case 0x00B1: return 0xB1;    // ±
    }
    return 0;
}

static uint32_t utf8_decode_step(const char **p, const char *end)
{
    if (*p >= end) return 0;
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t cp = *s++;
    if (cp == 0) return 0;
    if (cp < 0x80) {
        *p = (const char *)s;
        return cp;
    }
    int extra;
    if      ((cp & 0xE0) == 0xC0) { cp &= 0x1F; extra = 1; }
    else if ((cp & 0xF0) == 0xE0) { cp &= 0x0F; extra = 2; }
    else if ((cp & 0xF8) == 0xF0) { cp &= 0x07; extra = 3; }
    else {
        *p = (const char *)s;
        return 0xFFFD;
    }
    /* Q2PRO-X 1.5 2026-07-30 — HANG FIX.  Both malformed cases below used to
     * return WITHOUT advancing `*p`, so `while (p < end)` in the caller could
     * never make progress: a byte window whose last codepoint is truncated
     * (the ordinary result of passing a CHARACTER budget as a BYTE length for
     * Cyrillic text) spun forever, with the picture frozen and the sound thread
     * still running.  Advancing past the consumed bytes keeps the replacement
     * character behaviour identical for well-formed input while making
     * progress unconditional. */
    while (extra--) {
        if ((const char *)s >= end) {
            *p = end;                 /* truncated tail: consume it and stop */
            return 0xFFFD;
        }
        unsigned char c = *s++;
        if ((c & 0xC0) != 0x80) {
            *p = (const char *)s;     /* bad continuation: consume it and go on */
            return 0xFFFD;
        }
        cp = (cp << 6) | (c & 0x3F);
    }
    *p = (const char *)s;
    return cp;
}

static int draw_string(custom_font_role_t role, int x, int y, int flags, size_t len,
                              const char *utf8, int out_w, int out_h,
                              qhandle_t fallback_font)
{
    (void)flags;   /* legacy alignment handled by caller */
    if (!utf8 || !*utf8 || len == 0) return x;
    /* Warm both atlas handles; if both fail, fall back to legacy.
     * IFaceFont_DrawByteSized inside the loop handles per-byte
     * fallback if only one atlas is missing. */
    if (!ensure_square() && !ensure_tall()) {
        return R_DrawString(x, y, flags, len, utf8, fallback_font);
    }
    const char *p = utf8;
    const char *end = utf8 + len;
    while (p < end) {
        uint32_t cp = utf8_decode_step(&p, end);
        if (!cp) break;
        int b = cp1251_from_codepoint(cp);
        if (b == 0)
            b = '?';
        draw_byte(role, x, y, b, out_w, out_h, fallback_font);
        x += out_w;
    }
    return x;
}

int IFaceFont_DrawStringSized(int x, int y, int flags, size_t len,
                            const char *s, int w, int h, qhandle_t font)
{
    return draw_string(CUSTOM_FONT_BROWSER, x, y, flags, len, s, w, h, font);
}
int IFaceFont_DrawHudStringSized(int x, int y, int flags, size_t len,
                               const char *s, int w, int h, qhandle_t font)
{
    return draw_string(CUSTOM_FONT_HUD, x, y, flags, len, s, w, h, font);
}
int IFaceFont_DrawHudString(int x, int y, int flags, size_t len,
                          const char *s, qhandle_t font)
{
    return draw_string(CUSTOM_FONT_HUD, x, y, flags, len, s, IFACE_OUT_W, IFACE_OUT_H, font);
}

int IFaceFont_DrawString(int x, int y, int flags, size_t len,
                         const char *utf8, qhandle_t fallback_font)
{
    return IFaceFont_DrawStringSized(x, y, flags, len, utf8,
                                     IFACE_OUT_W, IFACE_OUT_H, fallback_font);
}
