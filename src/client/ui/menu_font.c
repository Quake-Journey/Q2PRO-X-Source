/*
Copyright (C) 2026 Q2PRO-X contributors

Q2PRO-X 2026-04-26: menu-only TTF-backed text renderer.

Renders menu titles, item labels, status hints, and value strings through
the Jost Medieval atlas (`pics/q2prox_menu_jost_bold.png`) as
proportional, smoothly-filtered text.  Stays out of the legacy
R_DrawChar / conchars 8x8 path.  Falls back cleanly to the legacy
UI_DrawString path when:

- the atlas / metrics fail to load, or
- `cl_menu_font_mode` is set to 0 (legacy menu text).

Glyph metrics come from src/client/ui/menu_font_jost.inc
(generated offline from Fonts/Jost Medieval Bold.ttf by
tools/gen_menu_jost_font.py).

License note: Jost Medieval is © 2025 Gophmann A.L., All rights
reserved.  Treat the TTF and any generated PNG/inc as PO-licensed for
internal builds.  Public redistribution requires PO/legal sign-off.
*/

#include <stdint.h>
#include "ui.h"          // pulls shared/common/cvar/refresh/client headers
#include "menu_font.h"

// Static glyph metrics — pulled from the offline atlas generator.
#define menu_font_glyph_t jost_glyph_t
#include "menu_font_jost.inc"
#undef menu_font_glyph_t
#include "menu_font_native.h"
typedef native_menu_glyph_t menu_font_glyph_t;

#define JOST_ATLAS_NAME "q2prox_menu_jost_bold"

/* Target pixel height of one Jost menu line in logical menu coords.
 * Matches MENU_SPACING (= CONCHAR_HEIGHT * 5/4 = 10) so menu row layout
 * doesn't need to be reflowed.  We render a 76-px source line into 12
 * logical pixels, which gives ~9 px cap height (slightly taller than
 * stock 8 px conchars caps — proportionally readable but not bigger
 * than the existing row stride). */
#define JOST_TARGET_LINE_H  12

// Cached state.
static cvar_t   *cl_menu_font_mode;
static qhandle_t menu_font_atlas;
static bool      atlas_tried;
static bool      atlas_warned;
static cvar_t *menu_font_family, *menu_font_file, *menu_font_bold;
static menu_font_glyph_t active_glyphs[JOST_BOLD_GLYPHS];
static float active_ascent = JOST_BOLD_ASCENT, active_line_h = JOST_BOLD_LINE_H;
static int active_width = JOST_BOLD_ATLAS_W, active_height = JOST_BOLD_ATLAS_H;
static bool native_active;
static unsigned font_revision;
unsigned UI_MenuFont_Revision(void) { return font_revision; }
bool UI_MenuFont_OwnsCvar(const cvar_t *var)
{
    return var && (var == cl_menu_font_mode || var == menu_font_family ||
                   var == menu_font_file || var == menu_font_bold);
}

static void default_metrics(void)
{
    native_active = false;
    active_ascent = JOST_BOLD_ASCENT; active_line_h = JOST_BOLD_LINE_H;
    active_width = JOST_BOLD_ATLAS_W; active_height = JOST_BOLD_ATLAS_H;
    for (int i = 0; i < JOST_BOLD_GLYPHS; i++) {
        const jost_glyph_t *g = &jost_bold_glyphs[i];
        active_glyphs[i] = (menu_font_glyph_t){g->cp, g->s, g->t, g->w, g->h, g->xoff, g->yoff, g->adv};
    }
}
static void font_changed(cvar_t *self)
{
    font_revision++;
    atlas_tried = false;
    atlas_warned = false;
}


// Keyed glyph lookup.  185 entries — linear scan after a small ASCII
// fast-path is fine; we don't draw enough text per frame for this to
// matter.  Could be hashed if it ever shows up in a profile.
static const menu_font_glyph_t *find_glyph(uint32_t cp)
{
    /* Jost Medieval's ASCII hyphen is a tiny decorative stroke that reads
     * as a dot at Q2PRO-X menu scale.  Route ordinary '-' through the
     * existing en-dash glyph so names like Q2PRO-X and HDR-effect remain
     * legible without changing the menu source strings. */
    if (!native_active && cp == 0x002D)
        cp = 0x2013;

    // ASCII fast path — entries are sorted by codepoint and ASCII is
    // the leading run starting at index 0 (cp 0x20 = first entry).
    if (cp >= 0x20 && cp <= 0x7E) {
        int idx = (int)(cp - 0x20);
        if (idx < JOST_BOLD_GLYPHS && active_glyphs[idx].cp == cp)
            return &active_glyphs[idx];
    }
    // Linear scan for the rest.
    for (int i = 0; i < JOST_BOLD_GLYPHS; i++) {
        if (active_glyphs[i].cp == cp)
            return &active_glyphs[i];
    }
    return NULL;
}

/* UTF-8 → codepoint decode.  Advances *p past the consumed bytes.
 * Returns the codepoint or 0xFFFD (replacement) for invalid bytes.
 * Returns 0 if input is exhausted. */
static uint32_t utf8_step(const char **p)
{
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
        // Invalid lead byte.
        *p = (const char *)s;
        return 0xFFFD;
    }
    while (extra--) {
        unsigned char c = *s++;
        if ((c & 0xC0) != 0x80) {
            *p = (const char *)s;
            return 0xFFFD;
        }
        cp = (cp << 6) | (c & 0x3F);
    }
    *p = (const char *)s;
    return cp;
}

/* Convert a source-pixel size to a logical-pixel size by the
 * JOST_TARGET_LINE_H / JOST_BOLD_LINE_H ratio.  Floating point internally
 * for sub-pixel accuracy; final draw rect rounds to the nearest int. */
static inline float jost_scale(void)
{
    return (float)JOST_TARGET_LINE_H / active_line_h;
}

static inline float jost_scaled(float scale_mul)
{
    if (scale_mul <= 0.0f)
        scale_mul = 1.0f;
    return jost_scale() * scale_mul;
}

static qhandle_t ensure_atlas(void)
{
    if (!atlas_tried) {
        atlas_tried = true;
        default_metrics();
        menu_font_atlas = 0;
        int mode = cl_menu_font_mode->integer;
        if (mode == 2 || mode == 3) {
            byte *pixels = NULL;
            const char *name = mode == 2 ? menu_font_family->string : menu_font_file->string;
            if (UI_NativeFont_Build(mode, name, menu_font_bold->integer != 0,
                    active_glyphs, JOST_BOLD_GLYPHS, &pixels, &active_ascent, &active_line_h)) {
                menu_font_atlas = R_UpdateMenuFontAtlas(MENU_FONT_ATLAS_SIZE, MENU_FONT_ATLAS_SIZE, pixels);
                Z_Free(pixels);
                if (menu_font_atlas) {
                    native_active = true;
                    active_width = active_height = MENU_FONT_ATLAS_SIZE;
                    Com_DPrintf("Menu font loaded: source=%d name=%s glyphs=%d ascent=%.2f height=%.2f atlas=%d\n",
                                mode, name, JOST_BOLD_GLYPHS, active_ascent, active_line_h, menu_font_atlas);
                }
            }
            if (!menu_font_atlas) {
                Com_WPrintf("Menu font '%s' could not be loaded; using Jost Medieval.\n", name);
                default_metrics();
            }
        }
        if (!menu_font_atlas) menu_font_atlas = R_RegisterPic(JOST_ATLAS_NAME);
        if (!menu_font_atlas && !atlas_warned) {
            atlas_warned = true;
            Com_WPrintf("Q2PRO-X menu font: failed to load %s — "
                        "falling back to legacy menu text path.\n",
                        JOST_ATLAS_NAME);
        }
    }
    return menu_font_atlas;
}

void UI_MenuFont_Init(void)
{
    if (!cl_menu_font_mode) {
        // 0 = legacy conchars, 1 = Jost (default).  Archived so the
        // user's preference survives restart.  Q2PRO-X-scoped flag
        // group same as cl_console_utf8_ru / cl_menu_utf8_ru.
        cl_menu_font_mode = Cvar_Get("cl_menu_font_mode", "1",
                                     CVAR_ARCHIVE);
        menu_font_family = Cvar_Get("cl_menu_font_family", "Segoe UI", CVAR_ARCHIVE);
        menu_font_file = Cvar_Get("cl_menu_font_file", "", CVAR_ARCHIVE);
        menu_font_bold = Cvar_Get("cl_menu_font_bold", "1", CVAR_ARCHIVE);
        cl_menu_font_mode->changed = font_changed;
        menu_font_family->changed = font_changed;
        menu_font_file->changed = font_changed;
        menu_font_bold->changed = font_changed;
        default_metrics();
    }
}

void UI_MenuFont_Restart(void)
{
    font_revision++;
    atlas_tried = false;
    atlas_warned = false;
    menu_font_atlas = 0;
}

bool UI_MenuFont_Enabled(void)
{
    if (!cl_menu_font_mode || !cl_menu_font_mode->integer)
        return false;
    return ensure_atlas() != 0;
}

int UI_MenuFont_LineHeight(void)
{
    return JOST_TARGET_LINE_H;
}

int UI_MenuRowCursorYOffset(void)
{
    /* Vertical offset to center a CONCHAR_HEIGHT-tall control glyph
     * inside the active row.  Jost rows are taller than 8 px so the
     * legacy cursor would otherwise stick to the top of the row. */
    if (!UI_MenuFont_Enabled())
        return 0;
    int row_h = JOST_TARGET_LINE_H;
    if (row_h <= CONCHAR_HEIGHT)
        return 0;
    return (row_h - CONCHAR_HEIGHT) / 2;
}

int UI_MenuRowHeight(void)
{
    if (UI_MenuFont_Enabled())
        return JOST_TARGET_LINE_H;
    return CONCHAR_HEIGHT;
}

int UI_MenuFont_TextWidth(const char *utf8)
{
    return UI_MenuFont_TextWidthScale(utf8, 1.0f);
}

int UI_MenuFont_TextWidthScale(const char *utf8, float scale_mul)
{
    if (!utf8 || !*utf8) return 0;
    if (scale_mul <= 0.0f)
        scale_mul = 1.0f;
    if (!UI_MenuFont_Enabled())
        return (int)((float)(UI_Utf8Cells(utf8) * CONCHAR_WIDTH) * scale_mul + 0.5f);
    float scale = jost_scaled(scale_mul);
    float advance = 0.0f;
    const char *p = utf8;
    for (;;) {
        uint32_t cp = utf8_step(&p);
        if (!cp) break;
        const menu_font_glyph_t *g = find_glyph(cp);
        if (!g) {
            // Missing — bill width as the '?' fallback.
            g = find_glyph('?');
        }
        if (g)
            advance += (float)g->adv * scale;
    }
    return (int)(advance + 0.5f);
}

/* ------------------------------------------------------------------------
 * Shared glyph iterator.
 *
 * The draw path and the layout query walk this and nothing else, so glyph
 * geometry has exactly one owner.  Duplicating the baseline-snap arithmetic
 * into a second reader is how the two silently drift apart.
 * ------------------------------------------------------------------------ */
typedef struct {
    const char *p;
    float       pen;
    float       baseline_f;
    float       scale;
} jost_iter_t;

static void jost_iter_begin(jost_iter_t *it, const char *utf8,
                            float x, float y, float scale)
{
    it->p = utf8;
    it->pen = x;
    it->scale = scale;
    /* Snap every glyph in this line to ONE shared baseline anchored to the
     * integer logical pixel for the line's ascent row.  Without this step
     * each glyph rounds its own y/h independently and tiny source-bbox
     * jitter (D bottom = ascent, H bottom = ascent + 1 due to AA) produces
     * visible 1-pixel baseline drift between adjacent letters ("TD" floating
     * above "n/M" in OpenTDM was the giveaway).
     *
     * Caller's `y` is the TOP of the row; the baseline lives at
     * `y + ascent*scale`.  Each glyph's bottom edge is then derived from the
     * shared baseline plus a per-glyph descender offset, so all caps and
     * lowercase share the same bottom and only descenders (`p`, `q`, `у`,
     * `р`) extend below. */
    it->baseline_f = y + active_ascent * scale;
}

static bool jost_iter_next(jost_iter_t *it, menu_font_layout_glyph_t *out)
{
    const float aw = (float)active_width;
    const float ah = (float)active_height;

    for (;;) {
        uint32_t cp = utf8_step(&it->p);
        if (!cp)
            return false;
        const menu_font_glyph_t *g = find_glyph(cp);
        if (!g) {
            g = find_glyph('?');
            if (!g) continue;
        }
        float adv = (float)g->adv * it->scale;
        if (g->w == 0 || g->h == 0) {
            it->pen += adv;         /* space and friends advance, draw nothing */
            continue;
        }
        /* Source bbox in 'la' anchor: top = yoff, bottom = yoff + h.
         *   above_baseline = ascent - yoff        (positive for normal glyphs)
         *   below_baseline = (yoff + h) - ascent  (positive for descenders) */
        float above_src = active_ascent - (float)g->yoff;
        float below_src = (float)g->yoff + (float)g->h - active_ascent;
        float gy_top    = it->baseline_f - above_src * it->scale;
        float gy_bottom = it->baseline_f + below_src * it->scale;
        if (!native_active && below_src < 0.0f) {
            /* Glyph stops above the baseline (rare; AA jitter).  Clamp so we
             * never emit a negative quad. */
            gy_bottom = it->baseline_f;
        }
        out->x  = it->pen + (float)g->xoff * it->scale;
        out->y  = gy_top;
        out->w  = (float)g->w * it->scale;
        out->h  = gy_bottom - gy_top;
        out->s1 = (float)g->s / aw;
        out->t1 = (float)g->t / ah;
        out->s2 = (float)(g->s + g->w) / aw;
        out->t2 = (float)(g->t + g->h) / ah;
        it->pen += adv;
        return true;
    }
}

void UI_DrawMenuText(int x, int y, int flags, const char *utf8)
{
    UI_DrawMenuTextScale(x, y, flags, utf8, 1.0f);
}

void UI_DrawMenuTextScale(int x, int y, int flags, const char *utf8,
                          float scale_mul)
{
    if (!utf8 || !*utf8) return;
    if (scale_mul <= 0.0f)
        scale_mul = 1.0f;
    // Jost off or atlas missing -> fall through to the legacy UI_DrawString
    // path so callers don't need to branch.  Legacy y is top-of-cell, same
    // as our y, so the call signatures match exactly.
    if (!UI_MenuFont_Enabled()) {
        R_SetScale(uis.scale / scale_mul);
        UI_DrawString(Q_rint(x / scale_mul), Q_rint(y / scale_mul), flags, utf8);
        R_SetScale(uis.scale);
        return;
    }
    qhandle_t atlas = ensure_atlas();
    if (!atlas) {
        R_SetScale(uis.scale / scale_mul);
        UI_DrawString(Q_rint(x / scale_mul), Q_rint(y / scale_mul), flags, utf8);
        R_SetScale(uis.scale);
        return;
    }

    float scale = jost_scaled(scale_mul);

    // Alignment: caller's x is the anchor.  CENTER and RIGHT need the
    // total pixel width up front so we can shift.
    int total_w = 0;
    if ((flags & UI_CENTER) == UI_CENTER || (flags & UI_RIGHT))
        total_w = UI_MenuFont_TextWidthScale(utf8, scale_mul);
    if ((flags & UI_CENTER) == UI_CENTER)
        x -= total_w / 2;
    else if (flags & UI_RIGHT)
        x -= total_w;

    /* Drop shadow handling is intentionally deferred for the first
     * Jost pass.  The legacy R_DrawChar drop-shadow uses an internal
     * trick (read draw.colors[0] alpha, draw black at +1/+1) that
     * doesn't fit cleanly into a public-API call sequence.  At normal
     * menu scale Jost is already much more readable than the legacy
     * atlas, so we ship without shadow and revisit if PO asks. */

    /* UI_ALTCOLOR semantics for Jost text — TZ §8 explicitly forbids
     * mutating the glyph byte index for modern text.  In the legacy
     * conchars path UI_ALTCOLOR samples atlas slot 0x80+'X' AND uses
     * draw.colors[1].u32 (which the engine keeps at U32_WHITE).  Net
     * effect: white text regardless of caller's R_SetColor.  Mirror
     * that here by forcing white for the duration of the draw, then
     * clearing on the way out so the next caller's draw doesn't see
     * stale state.  Caller convention is to R_SetColor() before each
     * draw, so a clobber-and-clear here is safe. */
    bool altcolor = (flags & UI_ALTCOLOR) != 0;
    if (altcolor)
        R_SetColor(U32_WHITE);

    /* Snap every glyph in this line to ONE shared baseline anchored
     * to the integer logical pixel for the line's ascent row.  Without
     * this step, each glyph rounds its own y/h independently and tiny
     * source-bbox jitter (D bottom = ascent, H bottom = ascent + 1 due
     * to AA) produces visible 1-pixel baseline drift between adjacent
     * letters (TD floating above n/M in "OpenTDM" was the giveaway).
     *
     * Snap policy: caller's `y` is the TOP of the row; baseline lives
     * at `y + ascent*scale` and we round that exactly once.  Each
     * glyph's bottom-edge in dest pixels is then derived from the
     * shared baseline plus a per-glyph descender offset, so all caps
     * and lowercase share the same y_bottom and only descender glyphs
     * (`p`, `q`, `у`, `р`, etc.) extend below.  Top edge scales
     * normally — taller-glyph callers get a taller quad, shorter
     * lowercase get a shorter quad, all bottoms align. */
    jost_iter_t it;
    jost_iter_begin(&it, utf8, (float)x, (float)y, scale);

    menu_font_layout_glyph_t q;
    while (jost_iter_next(&it, &q))
        R_DrawStretchPicUV(q.x, q.y, q.w, q.h, q.s1, q.t1, q.s2, q.t2, atlas);

    if (altcolor)
        R_ClearColor();
}

/*
 * Q2PRO-X 1.5: the same laid-out geometry the draw path emits, handed to a
 * caller instead of to the batcher.
 *
 * The Intro "match echo" primitive needs real glyph rectangles — a light
 * effect that hugs letters has to know where the letters physically are, and
 * a bounding box of the whole string would put it back in the business of
 * drawing rectangles around text, which is precisely what was rejected.
 *
 * This must never become a second copy of the layout maths.  Both this
 * function and UI_DrawMenuTextScale walk the SAME iterator, so a glyph the
 * caller lights is the glyph the batcher draws, at the same subpixel
 * position, forever.
 */
int UI_MenuFont_LayoutScale(int x, int y, int flags, const char *utf8,
                            float scale_mul,
                            menu_font_layout_glyph_t *out, int max_glyphs,
                            menu_font_layout_bound_t *bound)
{
    if (bound)
        memset(bound, 0, sizeof(*bound));
    if (!out || max_glyphs <= 0 || !utf8 || !*utf8)
        return 0;
    if (scale_mul <= 0.0f)
        scale_mul = 1.0f;
    if (!UI_MenuFont_Enabled() || !ensure_atlas())
        return 0;               /* legacy conchars carry no atlas geometry */

    float scale = jost_scaled(scale_mul);

    int total_w = 0;
    if ((flags & UI_CENTER) == UI_CENTER || (flags & UI_RIGHT))
        total_w = UI_MenuFont_TextWidthScale(utf8, scale_mul);
    if ((flags & UI_CENTER) == UI_CENTER)
        x -= total_w / 2;
    else if (flags & UI_RIGHT)
        x -= total_w;

    jost_iter_t it;
    jost_iter_begin(&it, utf8, (float)x, (float)y, scale);

    int count = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    menu_font_layout_glyph_t q;
    while (jost_iter_next(&it, &q)) {
        if (!count) {
            x0 = q.x; y0 = q.y; x1 = q.x + q.w; y1 = q.y + q.h;
        } else {
            x0 = min(x0, q.x);
            y0 = min(y0, q.y);
            x1 = max(x1, q.x + q.w);
            y1 = max(y1, q.y + q.h);
        }
        if (count < max_glyphs)
            out[count] = q;
        count++;
    }
    if (bound && count) {
        bound->x = x0;
        bound->y = y0;
        bound->w = x1 - x0;
        bound->h = y1 - y0;
    }
    return min(count, max_glyphs);
}

qhandle_t UI_MenuFont_Atlas(void)
{
    return UI_MenuFont_Enabled() ? ensure_atlas() : 0;
}
