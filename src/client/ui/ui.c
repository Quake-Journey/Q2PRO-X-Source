/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "ui.h"
#include "client/esports.h"
#include "client/input.h"
#include "common/prompt.h"
#include "../scr_oled.h"
#include "../menu_colors.h"
#include "../q2prox_cvar_info.h"

uiStatic_t    uis;

LIST_DECL(ui_menus);

cvar_t    *ui_debug;
static cvar_t    *ui_open;
static cvar_t    *ui_scale;
static void UI_Resize(void);
/* Process-lifetime gate for the one initial UIMENU_DEFAULT decision.  Later
 * disconnect/error calls keep their existing behavior even if this process
 * originally had a +connect/+map command line. */
static bool      ui_initial_default_open_pending = true;
/* Do not reset this in UI_Init/UI_Shutdown: an fs_restart during connection
 * must not erase evidence that the startup flow briefly opened the menu. */
static unsigned  ui_main_menu_open_count;
static char      ui_close_return_cmd[MAX_STRING_CHARS];

static void UI_RunCloseReturnCommand(void)
{
    if (!ui_close_return_cmd[0]) {
        return;
    }

    char cmd[MAX_STRING_CHARS];
    Q_strlcpy(cmd, ui_close_return_cmd, sizeof(cmd));
    ui_close_return_cmd[0] = '\0';
    Cbuf_AddText(&cmd_buffer, cmd);
}

// ===========================================================================

/*
=================
UI_PushMenu
=================
*/
void UI_PushMenu(menuFrameWork_t *menu)
{
    int i, j;

    if (!menu) {
        return;
    }

    UI_MenuSearchReset();
    UI_PersonalBeforePush();
    UI_ChoiceReset();
    UI_FavoritesCancel();
    const bool closing_page = uis.activeMenu != NULL;

    // if this menu is already present, drop back to that level
    // to avoid stacking menus by hotkeys
    for (i = 0; i < uis.menuDepth; i++) {
        if (uis.layers[i] == menu) {
            break;
        }
    }

    if (i == uis.menuDepth) {
        if (uis.menuDepth >= MAX_MENU_DEPTH) {
            Com_EPrintf("UI_PushMenu: MAX_MENU_DEPTH exceeded\n");
            return;
        }
        uis.layers[uis.menuDepth++] = menu;
    } else {
        for (j = i; j < uis.menuDepth; j++) {
            UI_PopMenu();
        }
        uis.menuDepth = i + 1;
    }

    if (menu->push && !menu->push(menu)) {
        uis.menuDepth--;
        return;
    }

    UI_PersonalCompose(menu);

    UI_Resize();

    Key_SetDest((Key_GetDest() & ~KEY_CONSOLE) | KEY_MENU);

    Con_Close(true);

    if (!uis.activeMenu) {
        // Q2PRO-X: warp coordinates are window-pixel space; add the active
        // presentation rect offset so the cursor lands at the right spot
        // when pillarbox aspect-fit is on.
        int wx = (int)((menu->mins[0] + UI_MenuBookViewport().x) / uis.scale) + scr_present.x;
        int wy = (int)((menu->mins[1] + UI_MenuBookViewport().y) / uis.scale) + scr_present.y;
        IN_WarpMouse(wx, wy);

        uis.mouseCoords[0] = menu->mins[0];
        uis.mouseCoords[1] = menu->mins[1];
        // We just warped the cursor inside the menu (which sits inside the
        // content rect by construction), so the next click is valid even
        // if no UI_MouseEvent fires before it.
        uis.mouseInside = true;

        uis.entersound = true;
    }

    uis.activeMenu = menu;
    if (closing_page) UI_MenuBookChanged(false);

    if (menu->name && !strcmp(menu->name, "main"))
        ui_main_menu_open_count++;

    UI_DoHitTest();

    if (menu->expose) {
        menu->expose(menu);
    }
    UI_VisualPage(menu);
}

/* Q2PRO-X 2026-04-28 modern menu responsive autoscale.
 *
 * Returns true and writes a `1/cand` scale value into `*out_scale`
 * iff modern autoscale should override the auto-derived ui_scale.
 *
 * Conditions:
 *   - cl_menu_visual_style == 1 (modern renderer)
 *   - cl_menu_modern_autoscale == 1
 *   - ui_scale == 0 (auto)  ← explicit ui_scale > 0 always wins.
 *   - menuDepth > 0 with valid bounds on the top layer.
 *
 * Algorithm: walk candidates {4, 3, 2, 1.5, 1} from biggest to
 * smallest, capped by the renderer's resolution/DPI-derived auto scale.
 * Fitting may shrink that scale, never enlarge a lower-resolution menu.
 * Compute the logical width that candidate would yield
 * (cw / cand).  Compare to the top layer's known content width
 * from the pass-1 Menu_Init.  Pick the largest candidate where
 * (content_w <= 0.92 * logical_w) AND (content_h <= 0.88 *
 * logical_h).  The bounds are approximately candidate-invariant
 * because items lay out at fixed glyph widths in logical pixels
 * — only the centering offset shifts with uis.width.  If nothing
 * fits, use 1x (the smallest supported scale). */
static bool UI_MenuModern_PickAutoScale(int cw, int ch,
                                        const menuFrameWork_t *m,
                                        float *out_scale)
{
    cvar_t *vis = Cvar_FindVar("cl_menu_visual_style");
    cvar_t *as  = Cvar_FindVar("cl_menu_modern_autoscale");
    if (!vis || vis->integer == 0)              return false;
    if (!as  || as->integer  == 0)              return false;
    if (!ui_scale || ui_scale->value > 0.0f)    return false;
    if (!m || m->nitems <= 0)                   return false;
    if (cw <= 0 || ch <= 0)                     return false;

    /* Q2PRO-X 2026-04-28 follow-up: use the same visible-bounds
     * helper as the modern panel so labelled separators and other
     * sentinel-rect items contribute to the height check.  Without
     * this autoscale under-counted content_h on g_config-style
     * menus and picked too-aggressive a candidate, leaving the
     * panel running off the bottom of the screen. */
    int x0, y0, x1, y1;
    if (!Menu_GetModernContentBounds(m, &x0, &y0, &x1, &y1))
        return false;
    int content_w = x1 - x0;
    int content_h = y1 - y0;
    if (content_w <= 0 || content_h <= 0)       return false;

    /* Leave 18% headroom on width (badge + padding) and 22% on
     * height (menu-hint band + top breathing).  Headroom widened
     * from the original 92/88 after PO reported the panel still
     * hiding behind the menu hint on tall menus like g_config. */
    static const float candidates[] = { 4.0f, 3.0f, 2.0f, 1.5f, 1.0f, 0.75f };
    const int logo_reserve = Menu_LogoPreviewReserve(m);
    const int bookmarks = UI_MenuBookRailBudget();
    const float base_scale = R_ClampScale(ui_scale);
    for (size_t i = 0; i < q_countof(candidates); i++) {
        float cand = candidates[i];
        if (!logo_reserve && cand < 1.f) continue;
        if (1.0f / cand < base_scale - 0.001f)
            continue;
        vrect_t available = UI_MenuBookArea(Q_rint(cw/cand), Q_rint(ch/cand), 1.f/cand);
        int logical_w = available.width, logical_h = available.height;
        /* Compact lists are centred. A long translated hint can exceed
         * the percentage allowance and cover the last rows. Measure it
         * at this candidate width using the footer's own wrap authority. */
        if (logo_reserve) {
            if (content_h + logo_reserve + Menu_StatusHeightForWidth(m, logical_w) + 24 > logical_h)
                continue;
        } else if (m->compact) {
            int bottom = logical_h / 2 + y1 - uis.height / 2;
            int footer = Menu_StatusHeightForWidth(m, logical_w);
            if (bottom + 16 > logical_h - footer)
                continue;
        }
        if ((!bookmarks || logical_w >= content_w + 2 * bookmarks || cand <= 1.f) &&
            content_w <= (int)(logical_w * 0.82f) &&
            content_h <= (int)(logical_h * 0.78f)) {
            *out_scale = 1.0f / cand;
            return true;
        }
    }
    *out_scale = 1.0f;
    return true;
}

static void UI_Resize(void)
{
    int i;
    const float old_scale = uis.scale;
    const vrect_t old_canvas = UI_MenuBookViewport();

    uis.scale = R_ClampScale(ui_scale);

    // Q2PRO-X: UI layout follows the active presentation rect so menus stay
    // inside the aspect-preserved content area instead of spilling into the
    // pillarbox black bars.
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;

    UI_MenuBookCanvas(Q_rint(cw * uis.scale), Q_rint(ch * uis.scale));
    uis.width = UI_MenuBookViewport().width;
    uis.height = UI_MenuBookViewport().height;

    /* Pass 1 — initial layout with auto / manual scale. */
    for (i = 0; i < uis.menuDepth; i++) {
        Menu_Init(uis.layers[i]);
    }

    /* Pass 2 — Q2PRO-X modern responsive autoscale.  Inspects the
     * top layer's bounds from pass 1 and picks the largest fit
     * candidate from {4x, 3x, 2x, 1.5x, 1x}.  Capped at one
     * additional Menu_Init per layer (so two passes total per
     * Resize) to avoid relayout loops. */
    if (uis.menuDepth > 0) {
        float new_scale;
        int scale_layer = uis.menuDepth - 1;
        while (scale_layer > 0 && uis.layers[scale_layer]->inherit_parent_scale)
            scale_layer--;
        if (UI_MenuModern_PickAutoScale(cw, ch,
                                        uis.layers[scale_layer],
                                        &new_scale) &&
            fabsf(new_scale - uis.scale) > 0.001f) {
            uis.scale  = new_scale;
            UI_MenuBookCanvas(Q_rint(cw * uis.scale), Q_rint(ch * uis.scale));
            uis.width = UI_MenuBookViewport().width;
            uis.height = UI_MenuBookViewport().height;
            for (i = 0; i < uis.menuDepth; i++) {
                Menu_Init(uis.layers[i]);
            }
        }
    }

    if (uis.menuDepth) {
        int header = UI_MenuSearchHeader(uis.layers[uis.menuDepth - 1]);
        if (header) {
            UI_MenuBookReserveHeader(header);
            uis.height = UI_MenuBookViewport().height;
            for (i = 0; i < uis.menuDepth; i++) Menu_Init(uis.layers[i]);
        }
    }

    // Navigation can change the fit without a mouse-move event. Preserve the
    // cursor's position in content pixels before hit-testing the resized menu.
    if (old_scale > 0.0f) {
        vrect_t area = UI_MenuBookViewport();
        uis.mouseCoords[0] = Q_rint((uis.mouseCoords[0]+old_canvas.x)*uis.scale/old_scale) - area.x;
        uis.mouseCoords[1] = Q_rint((uis.mouseCoords[1]+old_canvas.y)*uis.scale/old_scale) - area.y;
    }
}


/*
=================
UI_ForceMenuOff
=================
*/
void UI_ForceMenuOff(void)
{
    UI_ChoiceReset();
    CL_EsportsEditorClose();
    menuFrameWork_t *menu;
    int i;

    UI_FavoritesCancel();
    UI_VisualPage(NULL);
    for (i = 0; i < uis.menuDepth; i++) {
        menu = uis.layers[i];
        if (menu->pop) {
            menu->pop(menu);
        }
    }

    Key_SetDest(Key_GetDest() & ~KEY_MENU);
    UI_MenuBookReset();
    UI_MenuSearchReset();
    uis.menuDepth = 0;
    uis.activeMenu = NULL;
    uis.mouseTracker = NULL;
    uis.transparent = false;

    UI_RunCloseReturnCommand();
}

/*
=================
UI_PopMenu
=================
*/
void UI_PopMenu(void)
{
    menuFrameWork_t *menu;

    Q_assert(uis.menuDepth > 0);

    UI_ChoiceReset();
    UI_FavoritesCancel();
    UI_MenuSearchReset();
    menu = uis.layers[--uis.menuDepth];
    if (menu->pop) {
        menu->pop(menu);
    }

    if (!uis.menuDepth) {
        UI_ForceMenuOff();
        return;
    }

    uis.activeMenu = uis.layers[uis.menuDepth - 1];
    uis.mouseTracker = NULL;
    /* HF1 round 7: the page shown again shows the current settings (a page
     * opened from it may have changed one it shows too). */
    Menu_RefreshLiveValues(uis.activeMenu);

    UI_PersonalAfterPop();
    UI_MenuBookChanged(true);
    UI_VisualPage(uis.activeMenu);

    UI_Resize();
    UI_DoHitTest();
}

void UI_SetCloseReturnCommand(const char *cmd)
{
    if (!cmd || !cmd[0]) {
        ui_close_return_cmd[0] = '\0';
        return;
    }

    Q_strlcpy(ui_close_return_cmd, cmd, sizeof(ui_close_return_cmd));
}

void UI_ClearCloseReturnCommand(void)
{
    ui_close_return_cmd[0] = '\0';
}

/*
=================
UI_IsTransparent
=================
*/
bool UI_IsTransparent(void)
{
    if (!(Key_GetDest() & KEY_MENU)) {
        return true;
    }

    if (!uis.activeMenu || UI_VisualWorldMode() || UI_WeatherSeeThrough()) {
        return true;
    }

    // Ordinary menu backgrounds and scene admission share one policy.
    // Panel-only mode always needs the world outside the panel, even at 1.
    // Custom draw callbacks also need that world (bot pages, player preview,
    // dialogs). In full-screen mode they retain their own transparency flag.
    {
        cvar_t *menu_alpha = Cvar_Get("cl_menu_alpha", "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
        if (Menu_AlphaPanelOnly() || menu_alpha->value < 1.0f)
            return true;
        if (!uis.activeMenu->draw)
            return false;
    }

    return uis.activeMenu->transparent;
}

menuFrameWork_t *UI_FindMenu(const char *name)
{
    menuFrameWork_t *menu;

    LIST_FOR_EACH(menuFrameWork_t, menu, &ui_menus, entry) {
        if (!strcmp(menu->name, name)) {
            return menu;
        }
    }

    return NULL;
}

const char *UI_GetActiveMenuName(void)
{
    if (uis.activeMenu && uis.activeMenu->name)
        return uis.activeMenu->name;
    return NULL;
}

unsigned UI_GetMainMenuOpenCount(void)
{
    return ui_main_menu_open_count;
}

int UI_GetMenuStack(const char **names, int *cursors, int max_depth)
{
    int n = uis.menuDepth < max_depth ? uis.menuDepth : max_depth;
    for (int i = 0; i < n; i++) {
        names[i] = uis.layers[i]->name;
        // Find focused item index
        cursors[i] = -1;
        for (int j = 0; j < uis.layers[i]->nitems; j++) {
            menuCommon_t *item = uis.layers[i]->items[j];
            if (item->flags & QMF_HASFOCUS) {
                cursors[i] = j;
                break;
            }
        }
    }
    return n;
}

void UI_SetMenuCursor(int item_index)
{
    if (!uis.activeMenu || item_index < 0 || item_index >= uis.activeMenu->nitems)
        return;

    /* Q2PRO-X: used by menu-stack restore after vid_restart.  Route
     * through Menu_SetFocus so the bottom hint/status is rebuilt for the
     * restored cursor instead of staying on the first default item. */
    Menu_SetFocus(uis.activeMenu->items[item_index]);
}

/*
=================
UI_OpenMenu
=================
*/
void UI_OpenMenu(uiMenu_t type)
{
    menuFrameWork_t *menu = NULL;

    if (!uis.initialized) {
        return;
    }

    // close any existing menus
    UI_ForceMenuOff();

    switch (type) {
    case UIMENU_DEFAULT: {
        /* Startup menu is an idle-launch preference.  Explicit late commands
         * (+map/+connect/+demo/URL/alias) retain authority and never get a
         * transient menu opened over their loading/connection path.  Consume
         * this command-line gate once; later disconnects retain the established
         * ui_open behavior. */
        bool startup_allowed = true;
        if (ui_initial_default_open_pending) {
            startup_allowed = Com_IsColdIdleStartup();
            ui_initial_default_open_pending = false;
        }
        if (ui_open->integer && startup_allowed) {
            menu = UI_FindMenu("main");
        }
        break;
    }
    case UIMENU_MAIN:
        menu = UI_FindMenu("main");
        break;
    case UIMENU_GAME:
        menu = UI_FindMenu("game");
        if (!menu) {
            menu = UI_FindMenu("main");
        }
        break;
    case UIMENU_NONE:
        break;
    default:
        Q_assert(!"bad menu");
    }

    UI_PushMenu(menu);
}

//=============================================================================

/*
=================
UI_FormatColumns
=================
*/
void *UI_FormatColumns(int extrasize, ...)
{
    va_list argptr;
    char *buffer, *p;
    int i, j;
    size_t total = 0;
    char *strings[MAX_COLUMNS];
    size_t lengths[MAX_COLUMNS];

    va_start(argptr, extrasize);
    for (i = 0; i < MAX_COLUMNS; i++) {
        if ((p = va_arg(argptr, char *)) == NULL) {
            break;
        }
        strings[i] = p;
        total += lengths[i] = strlen(p) + 1;
    }
    va_end(argptr);

    buffer = UI_Malloc(extrasize + total + 1);
    if (extrasize > 0)
        memset(buffer, 0, extrasize);
    p = buffer + extrasize;
    for (j = 0; j < i; j++) {
        memcpy(p, strings[j], lengths[j]);
        p += lengths[j];
    }
    *p = 0;

    return buffer;
}

char *UI_GetColumn(char *s, int n)
{
    int i;

    for (i = 0; i < n && *s; i++) {
        s += strlen(s) + 1;
    }

    return s;
}

/*
=================
UI_CursorInRect
=================
*/
bool UI_CursorInRect(const vrect_t *rect)
{
    if (uis.mouseCoords[0] < rect->x) {
        return false;
    }
    if (uis.mouseCoords[0] >= rect->x + rect->width) {
        return false;
    }
    if (uis.mouseCoords[1] < rect->y) {
        return false;
    }
    if (uis.mouseCoords[1] >= rect->y + rect->height) {
        return false;
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Q2PRO-X Russian display-localization baseline — menu render path.
 *
 * Menu item text and bottom-hint strings flow through UI_DrawString /
 * UI_StringDimensions / Menu_DrawStatus. The stock conchars font has no
 * Cyrillic glyphs, so UTF-8 Russian fed straight at R_DrawString renders
 * as mojibake. The fix: route per-byte through a dual-font draw path.
 *
 *   ASCII byte (b < 0x80)                    -> uis.fontHandle (stock conchars,
 *                                                pixel-perfect classic look)
 *   UTF-8 lead byte + continuations -> decode -> uis.fontHandleRu at the
 *                                                CP1251 slot of the codepoint
 *                                                (supplementary Cyrillic atlas
 *                                                q2prox_console_font)
 *   Unmappable UTF-8 codepoint               -> '?' via uis.fontHandle
 *   Malformed UTF-8 lead / continuation      -> pass raw byte through
 *                                                uis.fontHandle (legacy safety)
 *
 * When CL_RussianDisplayEnabled() is false, or the RU atlas asset is
 * missing, the helpers collapse to a plain R_DrawString through
 * uis.fontHandle — exactly the pre-branch render path.
 * ---------------------------------------------------------------------- */

/* Unicode codepoint -> CP1251 byte for the Russian subset that may
 * appear in valid menu-source UTF-8. Mirrors con_cp_to_cp1251 in
 * console.c — same atlas target, same mapping. Returns 0 for "no slot
 * in atlas" so the caller can degrade to '?'. Kept duplicated rather
 * than shared-headered to keep this branch narrow; both copies are
 * pure data. */
static int ui_cp_to_cp1251(uint32_t cp)
{
    if (cp == 0x0401) return 0xA8;                                  // Ё
    if (cp == 0x0451) return 0xB8;                                  // ё
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);  // А..Я
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);  // а..я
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
    }
    return 0;
}

/* Consume one display unit from **p. On return:
 *   *out_byte = the byte to draw for this cell
 *   *out_font = uis.fontHandle or uis.fontHandleRu (or 0 if RU unavail)
 *   *p advances past whatever was consumed
 * Returns false only when input was exhausted. */
static bool ui_utf8_step(const char **p, byte *out_byte, qhandle_t *out_font,
                         qhandle_t font_ru_resolved)
{
    byte b = (byte)**p;
    if (!b) return false;

    if (b < 0x80 || !font_ru_resolved) {
        *out_byte = b;
        *out_font = uis.fontHandle;
        (*p)++;
        return true;
    }

    uint32_t cp = 0;
    int len;
    if      ((b & 0xE0) == 0xC0) { cp = b & 0x1F; len = 2; }
    else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; len = 3; }
    else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; len = 4; }
    else {
        // Invalid UTF-8 lead — pass the byte raw through stock conchars.
        *out_byte = b;
        *out_font = uis.fontHandle;
        (*p)++;
        return true;
    }

    const char *q = *p + 1;
    for (int i = 1; i < len; i++, q++) {
        byte c = (byte)*q;
        if ((c & 0xC0) != 0x80) {
            *out_byte = b;
            *out_font = uis.fontHandle;
            (*p)++;
            return true;
        }
        cp = (cp << 6) | (c & 0x3F);
    }

    *p = q;

    int cp1251 = ui_cp_to_cp1251(cp);
    if (cp1251 > 0) {
        *out_byte = (byte)cp1251;
        *out_font = font_ru_resolved;
        return true;
    }
    // Valid UTF-8 but no slot in atlas — fall back to '?' via ASCII font.
    *out_byte = '?';
    *out_font = uis.fontHandle;
    return true;
}

/* Lazy register the supplementary Cyrillic atlas on first draw that needs
 * it. Sticky-tried so repeated failures don't rehit FS per frame. */
qhandle_t UI_LegacyRussianFont(void)
{
    if (!uis.fontHandleRuTried) {
        uis.fontHandleRuTried = true;
        uis.fontHandleRu = R_RegisterFont("q2prox_console_font");
    }
    return uis.fontHandleRu;
}

/* Cell count = display units, not source bytes. Used by alignment math
 * (UI_DrawString CENTER / RIGHT) and by UI_StringDimensions so Russian
 * labels center correctly. Always consults the supplementary RU atlas
 * for consistency with the renderer (see UI_DrawString below). */
int UI_Utf8Cells(const char *s)
{
    if (!s) return 0;
    qhandle_t ru_font = UI_LegacyRussianFont();
    int cells = 0;
    while (*s) {
        byte b;
        qhandle_t f;
        if (!ui_utf8_step(&s, &b, &f, ru_font)) break;
        cells++;
    }
    return cells;
}

/* Draw a UTF-8 string through the dual-font path unconditionally.
 *
 * Route per-byte:
 *   - ASCII byte (b < 0x80) -> uis.fontHandle (stock conchars)
 *   - Valid UTF-8 -> decode -> CP1251 byte -> uis.fontHandleRu
 *   - Invalid UTF-8 / unmappable codepoint -> raw byte / '?' via
 *     uis.fontHandle (legacy safety)
 *
 * Deliberately independent of cl_console_utf8_ru. The cvar controls
 * *text-language selection* (status_ru / desc_ru / picker title), not
 * glyph routing. Making render unconditional keeps Russian device
 * names / labels readable regardless of cvar state, and matches the
 * always-on behavior the console uses for the same live-switch
 * safety reason. */
void UI_DrawString(int x, int y, int flags, const char *string)
{
    if (!string || !*string) return;

    qhandle_t ru_font = UI_LegacyRussianFont();

    /* Cell-counted alignment so Russian labels center/right-align
     * correctly regardless of UTF-8 byte width. */
    int cells;
    if ((flags & UI_CENTER) == UI_CENTER || (flags & UI_RIGHT)) {
        cells = UI_Utf8Cells(string);
        if ((flags & UI_CENTER) == UI_CENTER) {
            x -= cells * CONCHAR_WIDTH / 2;
        } else {
            x -= cells * CONCHAR_WIDTH;
        }
    }

    const char *p = string;
    while (*p) {
        byte b;
        qhandle_t f;
        if (!ui_utf8_step(&p, &b, &f, ru_font)) break;
        R_DrawChar(x, y, flags, b, f);
        x += CONCHAR_WIDTH;
    }
}

void UI_DrawChar(int x, int y, int flags, int ch)
{
    R_DrawChar(x, y, flags, ch, uis.fontHandle);
}

void UI_StringDimensions(vrect_t *rc, int flags, const char *string)
{
    /* Q2PRO-X 2026-04-26: Jost menu text path returns proportional pixel
     * width; falls back to legacy cell width when the modern path is off
     * or the atlas is missing.  Height tracks the text row stride too —
     * using CONCHAR_HEIGHT as a floor keeps existing hitbox math
     * (which assumes ≥8 px tall rows) safe. */
    if (UI_MenuFont_Enabled()) {
        int w = UI_MenuFont_TextWidth(string);
        if (w <= 0)
            w = CONCHAR_WIDTH * UI_Utf8Cells(string);
        rc->width = w;
        int h = UI_MenuFont_LineHeight();
        rc->height = h > CONCHAR_HEIGHT ? h : CONCHAR_HEIGHT;
    } else {
        rc->width = CONCHAR_WIDTH * UI_Utf8Cells(string);
        rc->height = CONCHAR_HEIGHT;
    }

    if ((flags & UI_CENTER) == UI_CENTER) {
        rc->x -= rc->width / 2;
    } else if (flags & UI_RIGHT) {
        rc->x -= rc->width;
    }
}

void UI_DrawRect8(const vrect_t *rc, int border, int c)
{
    R_DrawFill8(rc->x, rc->y, border, rc->height, c);   // left
    R_DrawFill8(rc->x + rc->width - border, rc->y, border, rc->height, c);   // right
    R_DrawFill8(rc->x + border, rc->y, rc->width - border * 2, border, c);   // top
    R_DrawFill8(rc->x + border, rc->y + rc->height - border, rc->width - border * 2, border, c);   // bottom
}

#if 0
void UI_DrawRect32(const vrect_t *rc, int border, uint32_t color)
{
    R_DrawFill32(rc->x, rc->y, border, rc->height, color);   // left
    R_DrawFill32(rc->x + rc->width - border, rc->y, border, rc->height, color);   // right
    R_DrawFill32(rc->x + border, rc->y, rc->width - border * 2, border, color);   // top
    R_DrawFill32(rc->x + border, rc->y + rc->height - border, rc->width - border * 2, border, color);   // bottom
}
#endif

//=============================================================================
/* Menu Subsystem */

/*
=================
UI_DoHitTest
=================
*/
bool UI_DoHitTest(void)
{
    menuCommon_t *item;

    if (!uis.activeMenu) {
        return false;
    }

    // Only process mouse tracking for active drag operations (sliders, lists).
    // Do NOT change focus on mere hover — focus changes only on click.
    if (!uis.mouseTracker) {
        return false;
    }

    item = uis.mouseTracker;

    if (!UI_IsItemSelectable(item)) {
        return false;
    }

    Menu_MouseMove(item);

    return false;
}

/*
=================
UI_MouseEvent
=================
*/
void UI_MouseEvent(int x, int y)
{
    if (Key_GetDest() & KEY_CONSOLE) {
        Con_MouseEvent(x, y);
        return;
    }
    // Q2PRO-X: raw window pixels → content-local pixels so menus stay
    // accurate inside an aspect-preserved (pillarbox) content rect.
    // mouseInside drives click rejection in UI_KeyEvent: motion still
    // updates coords (so dragging across the bars works) but a fresh
    // click in the bar gets swallowed.
    int cx, cy;
    uis.mouseInside = SCR_WindowToContent(x, y, &cx, &cy);
    if (!uis.mouseInside && UI_VisualWorldMode()==1 &&
        x>=0 && y>=0 && x<r_config.width && y<r_config.height) {
        cx=x-scr_present.x;
        cy=y-scr_present.y;
        uis.mouseInside=true;
    }

    int old_x = uis.mouseCoords[0], old_y = uis.mouseCoords[1];
    uis.mouseCoords[0] = Q_rint(cx * uis.scale) - UI_MenuBookViewport().x;
    uis.mouseCoords[1] = Q_rint(cy * uis.scale) - UI_MenuBookViewport().y;

    if (CL_EsportsEditing()) { CL_EsportsEditorMouse(cx, cy); return; }
    if (UI_VisualWorldMode()) { UI_VisualMouse(); return; }
    if (UI_ChoiceOpen()) {
        if (old_x != uis.mouseCoords[0] || old_y != uis.mouseCoords[1]) UI_ChoiceMouse();
        return;
    }
    if (UI_FavoritesMouse()) return;
    UI_MenuSearchMouse();
    UI_DoHitTest();
}

/*
=================
UI_Draw
=================
*/
void UI_Draw(unsigned realtime)
{
    int i;

    uis.realtime = realtime;

    if (!(Key_GetDest() & KEY_MENU)) {
        return;
    }

    UI_ChoiceTick();
    if (UI_PersonalRefreshMode()) UI_Resize();
    if (!uis.activeMenu) {
        return;
    }

    // Resync menu values from cvars after a --refresh action (e.g. AVFX preset
    // exec / defaults). Done here so the queued console command has already
    // executed. Refresh the whole stack, not only the active page: preset
    // actions live in a submenu, and the parent AVFX page must show the new
    // cvar values immediately when the user presses ESC back to it.
    if (uis.pendingRefresh) {
        uis.pendingRefresh = false;
        for (int i = 0; i < uis.menuDepth; i++) {
            Menu_RefreshValues(uis.layers[i]);
        }
    }

    /* Q2PRO-X 2026-04-26: live language switch reflow.  When the
     * effective menu language flips (cl_menu_utf8_ru change, or
     * upstream cl_console_utf8_ru change while inheriting), every
     * menu in the stack needs to re-Init so widths / cursor / badge
     * positions match the new label set.  Detected by comparing the
     * resolver result to a cached state.  Cheap when nothing changes
     * (one bool compare per frame). */
    {
        static int last_menu_lang_ru = -1;
        int now = CL_MenuRussianDisplayEnabled() ? 1 : 0;
        if (now != last_menu_lang_ru) {
            last_menu_lang_ru = now;
            UI_Resize();
        }
    }

    static unsigned font_revision;
    if (font_revision != UI_MenuFont_Revision()) {
        font_revision = UI_MenuFont_Revision();
        /* Font settings are live. External changes and pickers must update
         * their controls too, without committing other pages' draft values. */
        for (int i = 0; i < uis.menuDepth; i++) {
            Menu_RefreshFontValues(uis.layers[i]);
        }
        UI_Resize();
    }

    static unsigned appearance_revision;
    static int old_bookmarks;
    static bool had_search;
    static int old_footer;
    bool has_search = UI_MenuSearchEnabled(uis.activeMenu);
    const int bookmarks = UI_MenuBookLayoutKey();
    if (appearance_revision != MenuColors_LayoutRevision() || old_bookmarks != bookmarks ||
        had_search != has_search || old_footer != UI_FavoritesFooter()) {
        old_footer = UI_FavoritesFooter();
        appearance_revision = MenuColors_LayoutRevision();
        old_bookmarks = bookmarks;
        if (had_search && !has_search) UI_MenuSearchReset();
        had_search = has_search;
        UI_Resize();
    }
    R_ClearColor();
    R_SetScale(uis.scale);

    if (CL_EsportsEditing()) {
        int w = Q_rint(scr_present.width * uis.scale);
        int h = Q_rint(scr_present.height * uis.scale);
        R_DrawFill32(0, 0, w, h, MakeColor(8,12,20,185));
        CL_EsportsEditorDraw(uis.fontHandle);
        R_SetScale(uis.scale);
        R_SetColor(U32_WHITE);
        UI_DrawMenuText(w/2, 8, UI_CENTER, CL_MenuRussianDisplayEnabled() ?
            "Тяни индикатор ЛКМ. Enter или Esc — назад" : "Drag the indicator. Enter or Esc to return");
        goto draw_cursor;
    }
    if (UI_VisualWorldMode()) {
        UI_VisualDraw();
        goto draw_cursor;
    }
    menuFrameWork_t *drawn_menu = uis.activeMenu;
    char *saved_status = drawn_menu->status;
    const char *personal_help = UI_PersonalHoverHelp(drawn_menu);
    if (personal_help) drawn_menu->status = (char *)personal_help;

    UI_MenuBookBeginFrame();
    if (1) {
        // draw top menu
        if (uis.activeMenu->draw) {
            uis.activeMenu->draw(uis.activeMenu);
        } else {
            Menu_Draw(uis.activeMenu);
        }
    } else {
        // draw all layers
        for (i = 0; i < uis.menuDepth; i++) {
            if (uis.layers[i]->draw) {
                uis.layers[i]->draw(uis.layers[i]);
            } else {
                Menu_Draw(uis.layers[i]);
            }
        }
    }

    UI_PersonalDrawAdd(uis.activeMenu);
    UI_MenuBookDraw();
    UI_FavoritesDraw();
    UI_ChoiceDraw();
    if (personal_help) drawn_menu->status = saved_status;

draw_cursor:
    // draw custom cursor in fullscreen or desktop fullscreen mode
    // (skipped while OLED idle dim is suppressing cursors — otherwise the
    // bright custom cursor would stay on screen as a static dot during a
    // dim pulse and defeat the burn-in protection)
    if ((r_config.flags & (QVF_FULLSCREEN | QVF_DESKTOPFS)) &&
        !SCR_OledCursorSuppressed()) {
        int x=uis.mouseCoords[0]+UI_MenuBookViewport().x;
        int y=uis.mouseCoords[1]+UI_MenuBookViewport().y;
        bool full=UI_VisualWorldMode()==1 && (scr_present.x || scr_present.y);
        if (full) {
            R_SetPresentationRect(0,0,0,0);
            x+=Q_rint(scr_present.x*uis.scale);
            y+=Q_rint(scr_present.y*uis.scale);
        }
        R_DrawPic(x-uis.cursorWidth/2,y-uis.cursorHeight/2,uis.cursorHandle);
        if (full) R_SetPresentationRect(scr_present.x,scr_present.y,scr_present.width,scr_present.height);
    }

    if (ui_debug->integer) {
        UI_DrawString(uis.width - 4, 4, UI_RIGHT,
                      va("%3i %3i", uis.mouseCoords[0], uis.mouseCoords[1]));
    }

    // delay playing the enter sound until after the
    // menu has been drawn, to avoid delay while
    // caching images
    if (uis.entersound) {
        uis.entersound = false;
        S_StartLocalSound("misc/menu1.wav");
    }

    R_ClearColor();
    R_SetScale(1.0f);
}

void UI_StartSound(menuSound_t sound)
{
    switch (sound) {
    case QMS_IN:
        S_StartLocalSound("misc/menu1.wav");
        break;
    case QMS_MOVE:
        S_StartLocalSound("misc/menu2.wav");
        break;
    case QMS_OUT:
        S_StartLocalSound("misc/menu3.wav");
        break;
    case QMS_BEEP:
        S_StartLocalSound("misc/talk1.wav");
        break;
    default:
        break;
    }
}

/*
=================
UI_KeyEvent
=================
*/
void UI_KeyEvent(int key, bool down)
{
    menuSound_t sound;

    if (!uis.activeMenu) {
        return;
    }
    if (CL_EsportsEditing()) {
        CL_EsportsEditorKey(key, down, uis.mouseInside);
        if (!CL_EsportsEditing()) uis.pendingRefresh = true;
        return;
    }
    if (UI_VisualWorldMode() && UI_VisualKey(key, down)) return;
    if (UI_ChoiceKey(key, down)) return;

    if (!down) {
        if (key == K_MOUSE1) {
            uis.mouseTracker = NULL;
            UI_FavoritesKey(key, false);
        }
        return;
    }

    // Q2PRO-X: reject mouse-down clicks/wheel that originated in the
    // pillarbox black bars. Without this, sb_get_hud_mouse-style clamping
    // would land the cursor on the nearest content edge and could activate
    // an edge control. Drag releases (handled above for !down) are still
    // processed unconditionally so an in-flight drag can finish cleanly.
    if (key >= K_MOUSEFIRST && key <= K_MOUSELAST && !uis.mouseInside) {
        return;
    }
    if (UI_FavoritesKey(key, true)) return;

    /* Q2PRO-X 1.5 — the music buttons beside the wordmark are not menu items;
     * they own a round hit area of their own, outside the panel entirely, so
     * they are offered the click before the menu sees it.  They only claim it
     * when the cursor is actually on one of them. */
    if (key >= K_MOUSEFIRST && key <= K_MOUSELAST && UI_MenuBookDrawerAtCursor() && UI_MenuBookKey(key)) {
        UI_MenuSearchReset();
        return;
    }
    if (UI_MenuSearchKey(key)) return;
    if (uis.activeMenu && UI_MenuBookKey(key))
        return;
    if (UI_VisualKey(key, true)) return;
    if (key == K_MOUSE1 &&
        Q2PX_MusicButtons_Click(uis.mouseCoords[0], uis.mouseCoords[1])) {
        UI_StartSound(QMS_IN);
        return;
    }

    if (UI_PersonalRefreshMode()) UI_Resize();
    if (!uis.activeMenu) return;
    if (UI_PersonalAddKey(uis.activeMenu, key))
        return;

    if (UI_ChoiceStart(key)) return;
    sound = Menu_Keydown(uis.activeMenu, key);

    UI_StartSound(sound);
}

/*
=================
UI_CharEvent
=================
*/
void UI_CharEvent(int key)
{
    if (UI_ChoiceOpen()) return;
    if (UI_VisualWorldMode() || UI_FavoritesOwnInput()) return;
    if (key >= 32 && key < 127 && UI_MenuSearchText((char[]){key,0})) return;
    if (UI_MenuBookTabFocus()) return;
    menuCommon_t *item;
    menuSound_t sound;

    if (!uis.activeMenu) {
        return;
    }

    if ((item = Menu_ItemAtCursor(uis.activeMenu)) == NULL ||
        (sound = Menu_CharEvent(item, key)) == QMS_NOTHANDLED) {
        return;
    }

    UI_StartSound(sound);
}

/*
=================
UI_TextEvent
=================
*/
void UI_TextEvent(const char *utf8)
{
    if (UI_ChoiceOpen()) return;
    if (UI_VisualWorldMode() || UI_FavoritesOwnInput()) return;
    if (UI_MenuSearchText(utf8)) return;
    if (UI_MenuBookTabFocus()) return;
    menuCommon_t *item;
    menuSound_t sound;

    if (!uis.activeMenu || !utf8 || !*utf8) {
        return;
    }

    if ((item = Menu_ItemAtCursor(uis.activeMenu)) == NULL ||
        (sound = Menu_TextEvent(item, utf8)) == QMS_NOTHANDLED) {
        return;
    }

    UI_StartSound(sound);
}

static void UI_Menu_g(genctx_t *ctx)
{
    menuFrameWork_t *menu;

    LIST_FOR_EACH(menuFrameWork_t, menu, &ui_menus, entry)
        Prompt_AddMatch(ctx, menu->name);
}

static void UI_PushMenu_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        UI_Menu_g(ctx);
    }
}

static void UI_PushMenu_f(void)
{
    menuFrameWork_t *menu;
    char *s;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <menu>\n", Cmd_Argv(0));
        return;
    }
    s = Cmd_Argv(1);

    /* Q2PRO-X: mute the legacy built-in `demos` menu (registered by
     * M_Menu_Demos in src/client/ui/demos.c) and redirect any
     * `pushmenu demos` request to the modern demo browser overlay.
     * This covers every entry point — the upstream q2pro.menu
     * `browse demos` buttons, our own q2pro-x.menu2 entries, and any
     * console/script that types `pushmenu demos`. The legacy menu
     * structure stays registered so unknown scripts don't error out,
     * but it never actually opens. */
    if (!Q_stricmp(s, "demos")) {
        Cbuf_AddText(&cmd_buffer, "demo_browser_open\n");
        return;
    }

    menu = UI_FindMenu(s);
    if (menu) {
        if (!strcmp(Cmd_Argv(2),"--path") && Cmd_From()!=FROM_STUFFTEXT) {
            char setting[MAX_QPATH];
            Q_strlcpy(setting,Cmd_Argv(3),sizeof(setting));
            UI_PushMenuPath(menu,setting);
        } else UI_PushMenu(menu);
    } else {
        Com_Printf("No such menu: %s\n", s);
    }
}

static void UI_PopMenu_f(void)
{
    if (uis.activeMenu) {
        UI_PopMenu();
    }
}


static void UI_SetCursor_f(void)
{
    if (Cmd_Argc() < 2) return;
    UI_SetMenuCursor(Q_atoi(Cmd_Argv(1)));
}

// Read-only diagnostic: compare live resize with renderer restart without
// changing the selected menu, cursor, cvars or renderer state.
static void UI_LayoutInfo_f(void)
{
    UI_MenuBookInfo();
    UI_ChoiceInfo();
    UI_MenuSearchInfo();
    UI_FavoritesInfo();
    UI_VisualInfo();
    if (Cmd_Argc() == 2 && !strcmp(Cmd_Argv(1), "palette")) {
        if (!S_QualificationFixtures() || Cmd_FromConfig() ||
            (Cmd_From() != FROM_CONSOLE && Cmd_From() != FROM_CMDLINE))
            return;
        for (int i = MENU_COLOR_DIALOG_PANEL; i < MENU_COLOR_WINDOW_PANEL; i++) {
            color_t c = {.u32 = MenuColors_Get(i, MakeColor(17, 22, 29, 244))};
            Com_Printf("UI_PALETTE role=%d custom=%d rgba=#%02x%02x%02x%02x\n",
                i, MenuColors_Custom(i), c.u8[0], c.u8[1], c.u8[2], c.u8[3]);
        }
        return;
    }
    /* Read-only HF4 domain inventory, available only to an explicitly opted-in
     * local qualification process. Never changes cvars or opens any menu. */
    if (Cmd_Argc() == 2 && !strcmp(Cmd_Argv(1), "domains")) {
        if (!S_QualificationFixtures() || Cmd_FromConfig() ||
            (Cmd_From() != FROM_CONSOLE && Cmd_From() != FROM_CMDLINE))
            return;
        int rows = 0, infos = 0;
        menuFrameWork_t *menu;
        LIST_FOR_EACH(menuFrameWork_t, menu, &ui_menus, entry) {
            for (int i = 0; i < menu->nitems; i++) {
                menuCommon_t *item = menu->items[i];
                if (item->type != MTYPE_SLIDER)
                    continue;
                const menuSlider_t *s = (menuSlider_t *)item;
                Com_Printf("DOMAIN_MENU\t%s\t%s\t%.9g\t%.9g\t%.9g\n",
                           menu->name, s->cvar->name, s->minvalue,
                           s->maxvalue, s->step);
                rows++;
            }
        }
        for (int table = 0; table < 2; table++) {
            const q2prox_cvar_info_t *entries = table ? q2prox_cvar_info_q2pro : q2prox_cvar_info_q2prox;
            int count = table ? q2prox_cvar_info_q2pro_count : q2prox_cvar_info_q2prox_count;
            for (int i = 0; i < count; i++) {
                const q2prox_cvar_info_t *info = &entries[i];
                Com_Printf("DOMAIN_META\t%s\t%s\t%s\n", info->name,
                           info->values ? info->values : "",
                           info->values_ru ? info->values_ru : "");
                infos++;
            }
        }
        Com_Printf("DOMAIN_DONE menus=%d metadata=%d\n", rows, infos);
        return;
    }
    Com_Printf("UI_LAYOUT menu=%s depth=%d screen=%dx%d content=%dx%d "
               "logical=%dx%d scale=%.6f base=%.6f\n",
               UI_GetActiveMenuName() ? UI_GetActiveMenuName() : "none",
               uis.menuDepth, r_config.width, r_config.height,
               scr_present.width, scr_present.height, uis.width, uis.height,
               uis.scale, R_ClampScale(ui_scale));
    if (S_QualificationFixtures() && uis.activeMenu) {
        menuFrameWork_t *m = uis.activeMenu;
        for (int i = 0; i < m->nitems; i++) {
            menuCommon_t *it = m->items[i];
            Com_Printf("UI_ITEM %d type=%d flags=%x rect=%d,%d,%d,%d name=%s\n",
                       i, it->type, it->flags, it->rect.x, it->rect.y,
                       it->rect.width, it->rect.height, it->name ? it->name : "");
        }
    }
}

// Hidden fixture: real UI mouse routing without moving the desktop cursor or
// taking focus from the player. Requires the command-line-only qualification gate.
static void UI_TestClick_f(void)
{
    int button = K_MOUSE1;
    if (!S_QualificationFixtures() || Cmd_From() == FROM_STUFFTEXT)
        return;
    if (Cmd_Argc() != 3 && Cmd_Argc() != 4)
        return;
    const char *phase = Cmd_Argc() == 4 ? Cmd_Argv(3) : "";
    if (!strcmp(phase,"right")) button = K_MOUSE2;
    else if (!strcmp(phase,"wheelup")) button = K_MWHEELUP;
    else if (!strcmp(phase,"wheeldown")) button = K_MWHEELDOWN;
    else if (*phase && strcmp(phase,"down") && strcmp(phase,"move") && strcmp(phase,"up")) return;
    UI_MouseEvent(Q_atoi(Cmd_Argv(1)), Q_atoi(Cmd_Argv(2)));
    if (strcmp(phase,"move") && strcmp(phase,"up")) UI_KeyEvent(button, true);
    if (strcmp(phase,"move") && strcmp(phase,"down")) UI_KeyEvent(button, false);
}

static const cmdreg_t c_ui[] = {
    { "menu_pick_screen", UI_VisualPick_f },
    { "menu_compare_crosshair", UI_VisualCompare_f },
    { "_ui_layout_info", UI_LayoutInfo_f },
    { "forcemenuoff", UI_ForceMenuOff },
    { "pushmenu", UI_PushMenu_f, UI_PushMenu_c },
    { "popmenu", UI_PopMenu_f },
    { "_ui_setcursor", UI_SetCursor_f },

    { NULL, NULL }
};

static void ui_scale_changed(cvar_t *self)
{
    UI_Resize();
}

void UI_ModeChanged(void)
{
    ui_scale = Cvar_Get("ui_scale", "0", 0);
    ui_scale->changed = ui_scale_changed;
    UI_Resize();
}

static void UI_FreeMenus(void)
{
    menuFrameWork_t *menu, *next;

    LIST_FOR_EACH_SAFE(menuFrameWork_t, menu, next, &ui_menus, entry) {
        if (menu->free) {
            menu->free(menu);
        }
    }
    List_Init(&ui_menus);
}


/*
=================
UI_Init
=================
*/
void UI_Init(void)
{
    Cmd_Register(c_ui);
    if (S_QualificationFixtures())
        Cmd_AddCommand("_ui_test_click", UI_TestClick_f);

    UI_MenuBookInit();
    UI_MenuSearchInit();
    UI_FavoritesInit();
    UI_VisualInit();
    UI_WeatherInit();
    ui_debug = Cvar_Get("ui_debug", "0", 0);
    ui_open = Cvar_Get("ui_open", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Q2PRO-X: assume cursor is inside content rect until UI_MouseEvent
    // proves otherwise. Without this, the very first click after opening
    // a menu (before any mouse motion is received) would be rejected.
    uis.mouseInside = true;

    UI_ModeChanged();

    uis.fontHandle = R_RegisterFont("conchars");
    // Q2PRO-X: reset RU atlas lazy state so vid_restart reloads.
    uis.fontHandleRu = 0;
    uis.fontHandleRuTried = false;
    uis.fieldFontHandle = 0;
    uis.fieldFontHandleTried = false;
    // Q2PRO-X 2026-04-26: register cl_menu_font_mode + reset Jost atlas
    // lazy state so vid_restart picks up regenerated assets.
    UI_MenuFont_Init();
    UI_MenuFont_Restart();
    // Q2PRO-X 2026-04-28 review tail: reset the modern-menu logo
    // refresh handle so vid_restart / fs_restart / mod switch can't
    // feed a stale handle into R_DrawStretchPic.  Same restart-safety
    // pattern as Jost / ConFont / IFaceFont.
    MenuModern_VidRestart();
    uis.cursorHandle = R_RegisterPic("ch1");
    R_GetPicSize(&uis.cursorWidth, &uis.cursorHeight, uis.cursorHandle);

    for (int i = 0; i < NUM_CURSOR_FRAMES; i++) {
        uis.bitmapCursors[i] = R_RegisterPic(va("m_cursor%d", i));
    }

    uis.color.background.u32    = MakeColor(0,   0,   0, 255);
    uis.color.normal.u32        = MakeColor(15, 128, 235, 100);
    uis.color.active.u32        = MakeColor(15, 128, 235, 100);
    uis.color.selection.u32     = MakeColor(15, 128, 235, 100);
    uis.color.disabled.u32      = MakeColor(127, 127, 127, 255);

    strcpy(uis.weaponModel, "w_railgun.md2");

    // load custom menus
    UI_LoadScript();

    // load built-in menus
    M_Menu_PlayerConfig();
    M_Menu_Servers();
    M_Menu_Demos();
    M_Menu_Mods();
    UI_OTXInit();
    M_Menu_CoveringsPicker();
    M_Menu_VoiceMicPick();
    M_Menu_FontPickers();
    M_Menu_SoundDriver();
    M_Menu_VisPlayerModelColors();
    M_Menu_PlayerAppearance();
    M_Menu_ModCfgPresets();
    M_Menu_DemoAnalyticsColors();
    M_Menu_DemoItemTimerColors();
    UI_PersonalMenusInit();

    // Q2PRO-X: register the ui_avfx_save_custom command + build the
    // custom-preset overwrite-confirmation modal (pushed on demand, not
    // part of the ui_menus registry).
    UI_AVFX_PresetConfirm_Init();

    // Q2PRO-X 1.5: the Network God first-use Automatic permission modal —
    // registered here for the same reason, pushed only on demand.
    UI_NetworkGod_Confirm_Init();
#if USE_MAPGEN
    UI_MapGen_NoticeInit();
#endif

    Com_DPrintf("Registered %d menus.\n", List_Count(&ui_menus));

    uis.initialized = true;
}

/*
=================
UI_Shutdown
=================
*/
void UI_Shutdown(void)
{
    if (!uis.initialized) {
        return;
    }
    UI_ForceMenuOff();
    UI_WeatherFreeScenery();

    ui_scale->changed = NULL;

    PlayerModel_Free();

    UI_FreeMenus();
    UI_PersonalMenusShutdown();
    UI_OTXShutdown();

    Cmd_Deregister(c_ui);
    Cmd_RemoveCommand("_ui_test_click");
    Cmd_RemoveCommand("_ui_weather_info");
    Cmd_RemoveCommand("_ui_test_favorites_store");

    memset(&uis, 0, sizeof(uis));

    Z_LeakTest(TAG_UI);
}

/*
=================
UI_ReloadMenuProfile

Q2PRO-X 1.5 (TZ 2026-07-06): rebuild the standalone menu graph live, without a
vid_restart, so a change to cl_q2prox_menu_profile applies immediately.  This is
a MENU-ONLY reload (UI_Shutdown + UI_Init re-runs UI_LoadScript, which re-reads
the profile and parses the matching standalone file) — no renderer restart.

MUST be called from a deferred/command context, never directly from the cvar
`changed` callback: that fires while a menu item is being processed, and freeing
the menu graph underneath it would use-after-free.  cl_menu_profile_changed
(client/main.c) defers here via the command buffer.
=================
*/
void UI_ReloadMenuProfile(void)
{
    if (!uis.initialized)
        return;

    // Preserve whether a menu is currently open (read before UI_Shutdown
    // memsets uis), so a console-driven change rebuilds the graph silently
    // while a menu-driven change reopens the (now new-profile) root menu.
    bool was_open = uis.menuDepth > 0;

    UI_Shutdown();
    UI_Init();

    if (was_open)
        UI_OpenMenu(UIMENU_DEFAULT);
}
