/*
 * Q2PRO-X 1.5 — Game Statistics overlay.
 *
 * A read-only consumer of the Demo Library Module.  It owns presentation and
 * nothing else: it never opens a demo, never enumerates a directory and never
 * decides what a match is.  Every number it shows comes from one query over
 * the one immutable snapshot, so changing the tracked aliases or the date
 * window re-runs a query and reparses nothing.
 *
 * The interaction shell deliberately mirrors the accepted Demo Browser —
 * persistent geometry/alpha/scale/fullscreen, title-bar drag, resize grip,
 * pillarbox workspace, wheel and keyboard navigation, OLED UI protection,
 * bilingual chrome — so the two overlays feel like one product.
 *
 * Honesty rules that are enforced here rather than hoped for:
 *   - `Observed sessions / Зафиксированные сеансы` is shown as its own row
 *     with its own explanation, and is never used as a denominator;
 *   - a rate is printed only when its denominator is non-zero (no fake 0%,
 *     no fake 100%, no NaN);
 *   - excluded categories are visible, not hidden.
 */

#include "menu_colors.h"
#include "client.h"
#include "ui/ui.h"
#include "demo_browser.h"
#include "client/demo_library.h"
#include "scr_oled.h"
#include "interface_font.h"
#include "client/q2prox_textfield.h"
#include "game_stats_layout.h"
#include "client/demo_match_facts.h"

#include <limits.h>

/* ------------------------------------------------------------------ */
/* Tunables                                                            */
/* ------------------------------------------------------------------ */

#define GS_BASE_FONT_W      8
#define GS_BASE_FONT_H      8
#define GS_BASE_ROW_PAD     4
#define GS_BASE_PAD         6
#define GS_BASE_GRIP        12
#define GS_MIN_W            560
#define GS_MIN_H            320
#define GS_POS_DEFAULT      INT_MIN
#define GS_FIELD_MAX        256

typedef enum {
    GS_TAB_SUMMARY = 0,
    GS_TAB_MATCHES,
    GS_TAB_OPPONENTS,
    GS_TAB_MAPS,
    GS_TAB_MODES,
    GS_TAB_SEARCH,
    GS_TAB_DATA,
    GS_TAB_COUNT
} gs_tab_t;

static const char *const gs_tab_ids[GS_TAB_COUNT] = {
    "summary", "matches", "opponents", "maps", "modes", "search", "data"
};

/* ------------------------------------------------------------------ */
/* View model                                                          */
/* ------------------------------------------------------------------ */

/* Matches, Opponents, Maps and Search are grouped by mode, with the sections
 * collapsed until asked for.  A flat list of 110 matches across five modes is
 * a list you scroll, not one you read. */
typedef enum { GSV_GROUP = 0, GSV_DATA } gsv_kind_t;

typedef struct {
    uint8_t kind;
    int8_t  mode;       /* the section this row lives in */
    int16_t count;      /* group rows: how many data rows they hold */
    int     index;      /* data rows: index into the tab's source array */
} gs_view_row_t;

#define GS_MAX_VIEW     (DLI_MAX_LIST_ROWS * 2 + DLI_MODE_COUNT + 32)

/* Columns.  Widths are fractions of the list width so the table keeps its
 * proportions when the window is resized, and each one is draggable. */
/* Room for the widest column set with a little headroom.  The matches
 * table went from six columns to seven when the mod got its own, and a
 * set that does not fit writes past every per-column array there is. */
#define GS_MAX_COLS     10

typedef struct {
    const char *name_en;
    const char *name_ru;
    float       frac;       /* share of the list width */
    uint8_t     align;      /* 0 left, 1 right */
} gs_col_t;

/* ------------------------------------------------------------------ */
/* Cvars                                                               */
/* ------------------------------------------------------------------ */

static cvar_t *cl_game_stats_alpha;
static cvar_t *cl_game_stats_scale;
static cvar_t *cl_game_stats_x;
static cvar_t *cl_game_stats_y;
static cvar_t *cl_game_stats_w;
static cvar_t *cl_game_stats_h;
static cvar_t *cl_game_stats_show_details;
static cvar_t *cl_game_stats_detail_w;      /* legacy; migrated once, then 0 */
static cvar_t *cl_game_stats_layout;
static cvar_t *cl_game_stats_row_colors;
static cvar_t *cl_game_stats_pillarbox_workspace;
static cvar_t *cl_game_stats_fullscreen;
static cvar_t *cl_game_stats_remember_tab;
static cvar_t *cl_game_stats_last_tab;

extern cvar_t *cl_game_stats_days;
extern cvar_t *cl_game_stats_names;

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool     gs_visible;
static gs_tab_t gs_tab;
static int      gs_font_w = GS_BASE_FONT_W, gs_font_h = GS_BASE_FONT_H;
static int      gs_row_h  = GS_BASE_FONT_H + GS_BASE_ROW_PAD;
static int      gs_pad    = GS_BASE_PAD;
static int      gs_grip   = GS_BASE_GRIP;

static int      gs_win_x, gs_win_y, gs_win_w, gs_win_h;
static int      gs_hud_w, gs_hud_h;
static int      gs_mouse_px, gs_mouse_py, gs_mx, gs_my;
static bool     gs_dragging, gs_resizing;
static int      gs_drag_mx, gs_drag_my, gs_drag_wx, gs_drag_wy;
static int      gs_resize_mx, gs_resize_my, gs_resize_w, gs_resize_h;

static int      gs_close_x, gs_close_y, gs_close_w, gs_close_h;
static int      gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h;
static int      gs_tab_x[GS_TAB_COUNT], gs_tab_w[GS_TAB_COUNT];
static int      gs_tab_y, gs_tab_h;
static int      gs_list_x, gs_list_y, gs_list_w, gs_list_h;
static int      gs_grip_x, gs_grip_y;
static int      gs_alias_x, gs_alias_y, gs_alias_w;
/* Where the editable text actually starts, as last drawn.  The
 * label is a column of its own, so the click-to-caret mapping
 * cannot assume the value begins at the box edge. */
static int      gs_alias_text_x, gs_alias_text_cols;
static int      gs_days_x, gs_days_w;
static int      gs_pick_x, gs_pick_w;

/* Discovered-name picker.  Suggestions only: nothing is ever adopted without
 * an explicit click, and only recorder-POV identities are ever offered. */
static bool     gs_pick_open;
static dli_discovered_name_t gs_pick[DLI_MAX_DISCOVERED];
static int      gs_pick_n;
static unsigned gs_pick_gen = (unsigned)-1;
static int      gs_pick_x0, gs_pick_y0, gs_pick_w0, gs_pick_row_h;
static int      gs_btn_refresh_x, gs_btn_rebuild_x, gs_btn_clear_x, gs_btn_w;
static int      gs_ctl_h;

static gs_view_row_t gs_view[GS_MAX_VIEW];
static int      gs_view_count;
static bool     gs_view_dirty = true;

/* Everything the user arranged by hand lives in ONE versioned state, saved to
 * ONE global cvar.  Collapsed sections start closed, as asked: opening a tab
 * should show its shape, not dump every row it has. */
static gsl_state_t gs_lay;
static bool        gs_lay_loaded;
static bool        gs_lay_migrate_detail_w;
#define gs_collapsed    gs_lay.collapsed

static gs_col_t gs_cols[GS_MAX_COLS];
static int      gs_num_cols;
static int      gs_col_x[GS_MAX_COLS + 1];  /* left edge of each, plus the end */
static int      gs_col_drag = -1;           /* column whose right edge is held */

static int      gs_detail_x, gs_detail_w;
static int      gs_split_x, gs_split_w;    /* the grab bar itself */

/* The hint under the pointer, collected while drawing and rendered last
 * so it lands on top of everything. */
static char     gs_tip[256];
static int      gs_hdr_y;
static bool     gs_detail_drag;

static char     gs_search_buf[GS_FIELD_MAX];
static q2px_textfield_t gs_search;
static bool     gs_search_focus;
static int      gs_search_x, gs_search_y, gs_search_w;

static int      gs_play_x, gs_play_w;
static unsigned gs_last_click_ms;
static int      gs_last_click_row = -1;
/* Recent-row clicks in the pane share the double-click timer with the table,
 * so their row identities must not collide with real table row indices. */
#define GS_DOUBLE_CLICK_MS      400
#define GS_RECENT_CLICK_BASE    100000

static int      gs_scroll;
static int      gs_detail_scroll;
static int      gs_detail_lines;
static int      gs_detail_visible;
static int      gs_selected = -1;
static int      gs_visible_rows = 10;

/* Inline field editing.  `gs_field` is which control has focus, if any. */
typedef enum { GS_FIELD_NONE = 0, GS_FIELD_ALIASES, GS_FIELD_DAYS } gs_field_t;
static gs_field_t gs_field;
static char       gs_field_buf[GS_FIELD_MAX];
static q2px_textfield_t gs_edit;

static bool       gs_confirm_clear;

/* Match-list ordering.  Date-descending is the default because that is what a
 * player looks for first; the other keys exist so a long list can be read by
 * result or by map without leaving the overlay. */
typedef enum {
    GS_SORT_DATE = 0,
    GS_SORT_RESULT,
    GS_SORT_MODE,
    GS_SORT_MAP,
    GS_SORT_FRAGS,
    GS_SORT_COUNT
} gs_sort_t;

static gs_sort_t gs_sort_key = GS_SORT_DATE;
static bool      gs_sort_desc = true;

static int        gs_font_pic_ru;
static bool       gs_font_ru_tried;

static dli_stats_result_t gs_res;
static unsigned           gs_res_generation = (unsigned)-1;
static bool               gs_res_dirty = true;
static char               gs_res_alias_sig[GS_FIELD_MAX];
static int                gs_res_days_sig = -1;
static int64_t            gs_res_minsize_sig = -1;

/* ------------------------------------------------------------------ */
/* Colors / text                                                       */
/* ------------------------------------------------------------------ */

/* Forward: the geometry needs to know whether the tab draws a table, and
 * playback closes the overlay. */
static bool gs_tab_is_table(gs_tab_t tab);
static void gs_view_mark_dirty(void);
static void gs_layout_load(void);
static void gs_layout_store(void);
static void gs_set_tab(gs_tab_t t);
static void gs_draw_picker(int a, int font_pic, bool ru);
static bool gs_picker_click(void);
static void gs_detail_invalidate(void);
static void gs_play_row(int row_index);
static void gs_reveal_match_row(int row_index);
void        GS_Close(void);

static uint32_t gs_color(int r, int g, int b, int a)
{
    return MakeColor(r, g, b, a);
}

static int gs_alpha_u8(void)
{
    float a = cl_game_stats_alpha ? cl_game_stats_alpha->value : 0.85f;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    a *= SCR_OledGetUiAlpha();
    int v = (int)(a * 255.0f + 0.5f);
    return Q_clip(v, 8, 255);
}

static bool gs_hit(int x, int y, int w, int h);
static const char *gs_L_tab_tip(gs_tab_t tab, bool ru);
static const dli_file_t *gs_selected_file(const dli_match_row_t **out_row);
static bool gs_ru(void)
{
    return CL_RussianDisplayEnabled();
}

static int gs_cp_to_cp1251(uint32_t cp)
{
    if (cp == 0x0401) return 0xA8;
    if (cp == 0x0451) return 0xB8;
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);
    switch (cp) {
    case 0x2014: return 0x97;   case 0x2013: return 0x96;
    case 0x2026: return 0x85;   case 0x00AB: return 0xAB;
    case 0x00BB: return 0xBB;   case 0x2116: return 0xB9;
    case 0x00B0: return 0xB0;   case 0x00A0: return 0xA0;
    }
    return 0;
}

static void gs_ensure_font_ru(void)
{
    if (gs_font_ru_tried) return;
    gs_font_ru_tried = true;
    gs_font_pic_ru = R_RegisterFont("q2prox_console_font");
}

void GS_RegisterMedia(void)
{
    gs_font_ru_tried = false;
    gs_font_pic_ru = 0;
}

static int gs_glyph_count(const char *s)
{
    int n = 0;
    const char *p = s;
    while (*p) {
        if ((uint8_t)*p < 0x80) {
            p++;
            n++;
        } else {
            uint32_t cp = UTF8_ReadCodePoint(&p);
            if (gs_cp_to_cp1251(cp))
                n++;
        }
    }
    return n;
}

static int gs_draw_glyphs(int x, int y, int max_glyphs, const char *s, int font)
{
    if (!s || !*s || max_glyphs <= 0) return x;
    gs_ensure_font_ru();
    bool modern = IFaceFont_BrowserEnabled();
    const char *p = s;
    int drawn = 0;
    while (*p && drawn < max_glyphs) {
        uint8_t c0 = (uint8_t)*p;
        if (c0 < 0x80) {
            if (modern) IFaceFont_DrawByteSized(x, y, c0, gs_font_w, gs_font_h, font);
            else        R_DrawCharStretch(x, y, gs_font_w, gs_font_h, 0, c0, font);
            p++;
        } else {
            uint32_t cp = UTF8_ReadCodePoint(&p);
            int cell = gs_cp_to_cp1251(cp);
            /* Player names and map names are external data.  An emoji or a
             * codepoint outside the bundled CP1251 font is omitted instead
             * of being misreported as a product-owned question mark. */
            if (!cell) continue;
            if (modern)          IFaceFont_DrawByteSized(x, y, cell, gs_font_w, gs_font_h, font);
            else if (gs_font_pic_ru) R_DrawCharStretch(x, y, gs_font_w, gs_font_h, 0, cell, gs_font_pic_ru);
            else                 R_DrawCharStretch(x, y, gs_font_w, gs_font_h, 0, c0, font);
        }
        x += gs_font_w;
        drawn++;
    }
    return x;
}

static void gs_text(int x, int y, int max_w, const char *s, uint32_t color, int font)
{
    if (!s || !*s) return;
    int max_chars = max_w / gs_font_w;
    if (max_chars <= 0) return;

    R_SetColor(color);
    int total = gs_glyph_count(s);
    if (total <= max_chars) {
        gs_draw_glyphs(x, y, max_chars, s, font);
    } else if (max_chars > 3) {
        int gx = gs_draw_glyphs(x, y, max_chars - 3, s, font);
        gs_draw_glyphs(gx, y, 3, "...", font);
    } else {
        gs_draw_glyphs(x, y, max_chars, s, font);
    }
    R_ClearColor();
    R_SetAlpha(1.0f);
}

/* ------------------------------------------------------------------ */
/* Localised chrome                                                    */
/* ------------------------------------------------------------------ */

/* Remember the hint for whatever the pointer is over.  Called from the draw
 * pass, which is the only place that knows where each control ended up. */
static bool gs_hover(int x, int y, int w, int h, const char *en, const char *ru)
{
    if (!gs_hit(x, y, w, h))
        return false;
    Q_strlcpy(gs_tip, gs_ru() ? ru : en, sizeof(gs_tip));
    return true;
}

/* Draw the collected hint near the pointer, clipped into the window so it can
 * never be half off-screen. */
/* Every hint the overlay can show, decided from the laid-out geometry and the
 * current pointer.  Kept out of the draw pass so a test can ask the same
 * question without rendering a frame. */
static void gs_update_tip(void)
{
    gs_tip[0] = 0;

    /* First hit wins.  Letting a later control overwrite an earlier one is how
     * the period box came to report the Play button's hint, and how the detail
     * pane came to report the search box's. */
    for (int i = 0; i < GS_TAB_COUNT; i++)
        if (gs_hover(gs_tab_x[i], gs_tab_y, gs_tab_w[i], gs_tab_h,
                     gs_L_tab_tip((gs_tab_t)i, false),
                     gs_L_tab_tip((gs_tab_t)i, true)))
            return;

    if (gs_hover(gs_close_x, gs_close_y, gs_close_w, gs_close_h,
                 "Close the overlay. Esc does the same.",
                 "Закрыть оверлей. Esc делает то же самое."))
        return;
    if (gs_hover(gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h,
                 "Open the Game Statistics settings page in the menu.",
                 "Открыть страницу настроек статистики в меню."))
        return;

    if (gs_hover(gs_pick_x, gs_alias_y, gs_pick_w, gs_ctl_h,
                 "Names your OWN recordings were made under, with how many "
                 "demos carry each and when it was last used. Click one to "
                 "add or remove it. Opponents, spectators and MVD2 "
                 "participants are never offered: they are other people.",
                 "Ники, под которыми записаны ТВОИ демки, с числом демок и "
                 "датой последнего использования. Клик по строке добавляет "
                 "или убирает ник. Соперники, наблюдатели и участники MVD2 "
                 "здесь не предлагаются: это другие люди."))
        return;
    if (gs_hover(gs_alias_x, gs_alias_y, gs_alias_w, gs_ctl_h,
                 "The names counted as you. Click to edit; several names are "
                 "separated by commas. The current `name` is ALWAYS counted "
                 "as well; this list adds to it. Changing it re-answers "
                 "instantly and parses no demos.",
                 "Ники, которые считаются тобой. Клик — редактировать, "
                 "несколько ников разделяются запятыми. Текущий ник из `name` "
                 "учитывается ВСЕГДА; этот список его дополняет. Смена "
                 "отвечает мгновенно и ничего не разбирает заново."))
        return;
    if (gs_hover(gs_days_x, gs_alias_y, gs_days_w, gs_ctl_h,
                 "How far back to look, in whole local calendar days. "
                 "Widening it analyses only demos whose facts are missing; "
                 "narrowing it analyses nothing at all.",
                 "Насколько далеко смотреть, в целых локальных "
                 "календарных днях. Расширение разбирает только те демки, "
                 "фактов по которым ещё нет; сужение не разбирает ничего."))
        return;

    /* The button is always on screen, so it always explains itself -- and
     * when it is greyed out the hint says what would make it work. */
    if (!gs_selected_file(NULL)) {
        if (gs_hover(gs_play_x, gs_alias_y, gs_play_w, gs_ctl_h,
                     "Unavailable: select a match row on the Matches or Search "
                     "tab first, and this plays its demo.",
                     "Недоступно: выдели строку матча на вкладке «Матчи» или "
                     "«Поиск», и кнопка проиграет её демку."))
            return;
    } else if (gs_hover(gs_play_x, gs_alias_y, gs_play_w, gs_ctl_h,
                 "Play the demo of the selected match. A double click on the "
                 "row does the same. If it was recorded under another mod the "
                 "game switches to it first.",
                 "Проиграть демку выделенного матча. Двойной клик по "
                 "строке делает то же самое. Если демка записана под "
                 "другим модом, игра сначала переключится на него."))
        return;

    if (gs_hover(gs_btn_refresh_x, gs_alias_y, gs_btn_w, gs_ctl_h,
                 "Analyse new and changed demos only. Everything already "
                 "known is reused.",
                 "Разобрать только новые и изменившиеся демки. Всё уже "
                 "известное берётся готовым."))
        return;
    if (gs_hover(gs_btn_rebuild_x, gs_alias_y, gs_btn_w, gs_ctl_h,
                 "Re-analyse every demo in the current period from scratch. "
                 "Slower, and the honest thing to do after the analysis "
                 "itself changes.",
                 "Пересчитать все демки текущего периода с нуля. "
                 "Дольше, и это то, что нужно делать после изменений в самом "
                 "разборе."))
        return;
    if (gs_hover(gs_btn_clear_x, gs_alias_y, gs_btn_w, gs_ctl_h,
                 "Drop every stored match fact. File metadata, demos, "
                 "favourites and playlists are kept. Asks for confirmation "
                 "first.",
                 "Удалить все сохранённые факты матчей. Метаданные "
                 "файлов, демки, избранное и плейлисты остаются. Сначала "
                 "спросит подтверждение."))
        return;

    /* The search box is laid out at full content width, so testing it on every
     * tab made it swallow the detail pane. */
    if (gs_tab == GS_TAB_SEARCH &&
        gs_hover(gs_search_x, gs_search_y, gs_search_w, gs_ctl_h,
                 "Type any part of a word: a map, an opponent's name, a mod, "
                 "a mode or a demo file name. Matching is case-insensitive.",
                 "Введи часть слова: карту, ник соперника, мод, "
                 "режим или имя файла демки. Регистр не важен."))
        return;

    /* The pane on the right describes the selected row; say so, instead of
     * leaving the last control that happened to overlap it talking. */
    if (gs_detail_w > 0 &&
        gs_hover(gs_detail_x, gs_hdr_y, gs_detail_w,
                 gs_list_y + gs_list_h - gs_hdr_y,
                 "What the selected row is. The contents follow the tab, and "
                 "nothing here is derived from something the demos do not "
                 "carry.",
                 "Что из себя представляет выделенная строка. Содержимое "
                 "зависит от вкладки, и ничего здесь не выведено из того, "
                 "чего в демках нет."))
        return;

    if (gs_detail_w > 0 &&
        gs_hover(gs_split_x - 2, gs_hdr_y, gs_split_w + 4,
                 gs_list_y + gs_list_h - gs_hdr_y,
                 "Drag to give the table or the pane more room.",
                 "Потяни, чтобы дать больше места таблице или панели."))
        return;
}

static void gs_draw_tip(int a, int font_pic)
{
    if (!gs_tip[0])
        return;

    int glyphs = gs_glyph_count(gs_tip);
    int max_cols = max(16, (gs_win_w - gs_pad * 4) / gs_font_w);
    int cols = min(glyphs, max_cols);
    int lines = (glyphs + cols - 1) / max(1, cols);
    if (lines < 1) lines = 1;

    int w = cols * gs_font_w + 8;
    int h = lines * gs_font_h + 6;
    int x = gs_mx + gs_font_w;
    int y = gs_my + gs_row_h;

    if (x + w > gs_win_x + gs_win_w - 2) x = gs_win_x + gs_win_w - 2 - w;
    if (y + h > gs_win_y + gs_win_h - 2) y = gs_my - h - 2;
    if (x < gs_win_x + 2) x = gs_win_x + 2;
    if (y < gs_win_y + 2) y = gs_win_y + 2;

    R_DrawFill32(x, y, w, h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, gs_color(18, 20, 30, max(a, 230))));
    R_DrawFill32(x, y, w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(x, y + h - 1, w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(x, y, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(x + w - 1, y, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));

    /* Wrap by glyphs, not by bytes: the text is CP1251 for the Russian
     * atlas and cutting it mid-character would draw rubbish. */
    const char *p = gs_tip;
    for (int ln = 0; ln < lines && *p; ln++) {
        char part[256];
        int taken = 0;
        size_t o = 0;
        while (*p && taken < cols && o + 4 < sizeof(part)) {
            unsigned char c = (unsigned char)*p;
            int seq = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
            for (int k = 0; k < seq && *p; k++)
                part[o++] = *p++;
            taken++;
        }
        part[o] = 0;
        gs_text(x + 4, y + 3 + ln * gs_font_h, w - 8, part,
                MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(220, 228, 245, 255)), font_pic);
    }
}

/* What each tab is for.  Written for someone who has not read the code. */
static const char *gs_L_tab_tip(gs_tab_t tab, bool ru)
{
    switch (tab) {
    case GS_TAB_SUMMARY:
        return ru ? "Итоги за выбранный период: матчи, победы и поражения, "
                    "фраги, любимая карта и режим."
                  : "Totals for the selected period: matches, wins and losses, "
                    "frags, favourite map and mode.";
    case GS_TAB_MATCHES:
        return ru ? "Каждый матч отдельной строкой, сгруппировано по режимам. "
                    "Двойной клик — проиграть демку."
                  : "Every match as a row, grouped by mode. Double click to "
                    "play the demo.";
    case GS_TAB_OPPONENTS:
        return ru ? "С кем ты играл. Имена берутся из финальной таблицы счёта "
                    "— это единственное место, где клиентская демка их знает."
                  : "Who you played against. The names come from the final "
                    "scoreboard, the only place a client demo carries them.";
    case GS_TAB_MAPS:
        return ru ? "Карты: сколько матчей, победы и поражения, фраги и когда "
                    "играл последний раз."
                  : "Maps: how many matches, wins and losses, frags, and when "
                    "you last played there.";
    case GS_TAB_MODES:
        return ru ? "Итоги по режимам игры: дуэль, FFA, TDM и остальные."
                  : "Totals per game mode: duel, FFA, TDM and the rest.";
    case GS_TAB_SEARCH:
        return ru ? "Поиск по части слова: карта, ник соперника, мод, режим, "
                    "имя файла демки."
                  : "Search by any part of a word: map, opponent name, mod, "
                    "mode, demo file name.";
    default:
        return ru ? "Что было разобрано и что осталось неизвестным: файлы, "
                    "факты, причины отсутствия результата."
                  : "What was analysed and what stayed unknown: files, facts, "
                    "and the reasons a result is missing.";
    }
}

static const char *gs_L_title(void)
{ return gs_ru() ? "Q2PRO-X  Статистика игры" : "Q2PRO-X  Game Statistics"; }

static const char *gs_L_tab(gs_tab_t t)
{
    bool ru = gs_ru();
    switch (t) {
    case GS_TAB_SUMMARY:   return ru ? "Сводка"    : "Summary";
    case GS_TAB_MATCHES:   return ru ? "Матчи"     : "Matches";
    case GS_TAB_OPPONENTS: return ru ? "Соперники" : "Opponents";
    case GS_TAB_MAPS:      return ru ? "Карты"     : "Maps";
    case GS_TAB_MODES:     return ru ? "Режимы"    : "Modes";
    case GS_TAB_SEARCH:    return ru ? "Поиск"     : "Search";
    default:               return ru ? "Данные"    : "Data";
    }
}

static const char *gs_L_result(dli_result_t r)
{
    bool ru = gs_ru();
    switch (r) {
    case DLI_RESULT_WIN:  return ru ? "победа"   : "win";
    case DLI_RESULT_LOSS: return ru ? "поражение": "loss";
    case DLI_RESULT_DRAW: return ru ? "ничья"    : "draw";
    default:              return ru ? "неизвестно" : "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Query refresh                                                       */
/* ------------------------------------------------------------------ */

static void gs_mark_dirty(void)
{
    gs_res_dirty = true;
}

static int gs_row_cmp(const dli_match_row_t *a, const dli_match_row_t *b)
{
    switch (gs_sort_key) {
    case GS_SORT_RESULT: return (int)a->result - (int)b->result;
    case GS_SORT_MODE:   return (int)a->mode   - (int)b->mode;
    case GS_SORT_MAP:    return Q_stricmp(a->map, b->map);
    case GS_SORT_FRAGS:  return a->frags - b->frags;
    default:
        return (a->date > b->date) - (a->date < b->date);
    }
}

static void gs_sort_rows(void)
{
    for (int i = 1; i < gs_res.num_rows; i++) {
        dli_match_row_t tmp = gs_res.rows[i];
        int j = i - 1;
        while (j >= 0) {
            int c = gs_row_cmp(&gs_res.rows[j], &tmp);
            if (gs_sort_desc ? (c >= 0) : (c <= 0))
                break;
            gs_res.rows[j + 1] = gs_res.rows[j];
            j--;
        }
        gs_res.rows[j + 1] = tmp;
    }
}

static void gs_requery(void)
{
    const dli_snapshot_t *snap = DLI_GetSnapshot();
    const char *aliases = cl_game_stats_names ? cl_game_stats_names->string : "";
    int days = cl_game_stats_days ? cl_game_stats_days->integer : 7;
    int64_t minsize = DLI_MinDemoSizeBytes();

    if (!gs_res_dirty && snap->generation == gs_res_generation &&
        gs_res_days_sig == days && gs_res_minsize_sig == minsize &&
        !strcmp(gs_res_alias_sig, aliases))
        return;

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet(aliases, Cvar_VariableString("name"), &q.aliases);
    q.cutoff = DLI_LocalCalendarCutoff(days);
    q.min_size = minsize;
    q.intro_projection = false;

    /* Pure query over facts already in memory: an alias edit or a narrower
     * date window costs zero demo parses. */
    DLI_QueryGameStats(snap, &q, &gs_res);

    gs_res_generation = snap->generation;
    gs_res_days_sig   = days;
    gs_res_minsize_sig = minsize;
    Q_strlcpy(gs_res_alias_sig, aliases, sizeof(gs_res_alias_sig));
    gs_res_dirty = false;
    gs_sort_rows();
    gs_view_mark_dirty();
}

/* ------------------------------------------------------------------ */
/* Geometry                                                            */
/* ------------------------------------------------------------------ */

static void gs_apply_scale(void)
{
    float s = cl_game_stats_scale ? cl_game_stats_scale->value : 1.5f;
    s = Q_clipf(s, 0.1f, 3.0f);
    gs_font_w = max(4, (int)(GS_BASE_FONT_W * s + 0.5f));
    gs_font_h = max(4, (int)(GS_BASE_FONT_H * s + 0.5f));
    gs_row_h  = gs_font_h + max(2, (int)(GS_BASE_ROW_PAD * s + 0.5f));
    gs_pad    = max(3, (int)(GS_BASE_PAD * s + 0.5f));
    gs_grip   = max(8, (int)(GS_BASE_GRIP * s + 0.5f));
    gs_ctl_h  = gs_row_h + 2;
}

static void gs_layout(int hud_w, int hud_h)
{
    gs_hud_w = hud_w;
    gs_hud_h = hud_h;
    gs_apply_scale();

    bool fullscreen = cl_game_stats_fullscreen && cl_game_stats_fullscreen->integer;

    int want_w = cl_game_stats_w ? cl_game_stats_w->integer : 0;
    int want_h = cl_game_stats_h ? cl_game_stats_h->integer : 0;
    if (want_w <= 0) want_w = min(hud_w - gs_pad * 2, max(GS_MIN_W, hud_w * 3 / 4));
    if (want_h <= 0) want_h = min(hud_h - gs_pad * 2, max(GS_MIN_H, hud_h * 3 / 4));

    if (fullscreen) {
        gs_win_x = 0; gs_win_y = 0;
        gs_win_w = hud_w; gs_win_h = hud_h;
    } else {
        gs_win_w = Q_clip(want_w, GS_MIN_W, hud_w);
        gs_win_h = Q_clip(want_h, GS_MIN_H, hud_h);
        int px = cl_game_stats_x ? cl_game_stats_x->integer : GS_POS_DEFAULT;
        int py = cl_game_stats_y ? cl_game_stats_y->integer : GS_POS_DEFAULT;
        gs_win_x = (px == GS_POS_DEFAULT) ? (hud_w - gs_win_w) / 2 : px;
        gs_win_y = (py == GS_POS_DEFAULT) ? (hud_h - gs_win_h) / 2 : py;
        gs_win_x = Q_clip(gs_win_x, 0, max(0, hud_w - gs_win_w));
        gs_win_y = Q_clip(gs_win_y, 0, max(0, hud_h - gs_win_h));
    }

    int header_h = gs_row_h + 4;
    gs_close_w = gs_font_w * 3;
    gs_close_h = header_h - 4;
    gs_close_x = gs_win_x + gs_win_w - gs_close_w - 4;
    gs_close_y = gs_win_y + 2;

    /* Settings gear, in the same place and with the same job as the one in
     * the other Q2PRO-X overlays: open this overlay's menu page. */
    gs_gear_w = gs_close_w;
    gs_gear_h = gs_close_h;
    gs_gear_x = gs_close_x - gs_gear_w - 4;
    gs_gear_y = gs_close_y;

    /* Controls row: aliases field, days field, three actions. */
    int cy = gs_win_y + header_h + gs_pad;
    gs_alias_y = cy;
    gs_btn_w   = gs_font_w * 10;
    int right  = gs_win_x + gs_win_w - gs_pad;
    gs_btn_clear_x   = right - gs_btn_w;
    gs_btn_rebuild_x = gs_btn_clear_x - gs_pad - gs_btn_w;
    gs_btn_refresh_x = gs_btn_rebuild_x - gs_pad - gs_btn_w;
    /* Play sits in its own slot between the period box and the actions.
     * It used to be placed as "just left of refresh" exactly like the period
     * box, so their right edges coincided and the wider button lay on top of
     * the box: hovering the period reported the Play hint, and a click landed
     * on whichever was tested first. */
    gs_play_w  = gs_font_w * 12;
    gs_play_x  = gs_btn_refresh_x - gs_pad - gs_play_w;
    gs_days_w  = gs_font_w * 6;
    gs_days_x  = gs_play_x - gs_pad - gs_days_w;
    /* A small picker button beside the alias box.  Typing a nickname from
     * memory is how a typo silently empties the whole statistic; the names
     * this machine has actually recorded under are already known. */
    gs_pick_w  = gs_font_w * 3;
    gs_pick_x  = gs_days_x - gs_pad - gs_pick_w;
    gs_alias_x = gs_win_x + gs_pad;
    gs_alias_w = max(gs_font_w * 8, gs_pick_x - gs_pad - gs_alias_x);

    gs_tab_y = cy + gs_ctl_h + gs_pad;
    gs_tab_h = gs_row_h;
    int tx = gs_win_x + gs_pad;
    for (int i = 0; i < GS_TAB_COUNT; i++) {
        int w = (gs_glyph_count(gs_L_tab((gs_tab_t)i)) + 2) * gs_font_w;
        gs_tab_x[i] = tx;
        gs_tab_w[i] = w;
        tx += w + 2;
    }

    /* The search box lives above the list, on its own tab only. */
    int list_top = gs_tab_y + gs_tab_h + gs_pad;
    gs_search_x = gs_win_x + gs_pad;
    gs_search_w = gs_win_w - gs_pad * 2;
    gs_search_y = list_top;
    if (gs_tab == GS_TAB_SEARCH)
        list_top += gs_ctl_h + gs_pad / 2;

    int content_x = gs_win_x + gs_pad;
    int content_w = gs_win_w - gs_pad * 2;

    /* The pane on the right, with a splitter.  Kept off entirely when the
     * window is too narrow to hold a table and a pane at once. */
    /* The bar is wide enough to aim at with a mouse. */
    gs_split_w = max(4, gs_font_w / 2);

    gs_layout_load();

    /* Summary and Data are totals: there is no selected row to describe, and a
     * pane saying "this tab is totals" adds nothing.  Give the space back. */
    const bool tab_has_detail = gs_tab != GS_TAB_SUMMARY && gs_tab != GS_TAB_DATA;

    /* One-time migration of the legacy pixel width, performed here because
     * this is the first place a real content width exists. */
    if (gs_lay_migrate_detail_w && content_w > 0) {
        gs_lay_migrate_detail_w = false;
        int px = cl_game_stats_detail_w ? cl_game_stats_detail_w->integer : 0;
        if (px > 0) {
            float frac = Q_clipf((float)px / (float)content_w,
                                 GSL_DETAIL_MIN, GSL_DETAIL_MAX);
            for (int t = 0; t < GSL_MAX_TABS; t++)
                gs_lay.detail_frac[t] = frac;
        }
        Cvar_SetInteger(cl_game_stats_detail_w, 0, FROM_CODE);
        gs_layout_store();
    }

    int want_detail = 0;
    if (tab_has_detail && gs_lay.detail_open[gs_tab] &&
        cl_game_stats_show_details && cl_game_stats_show_details->integer) {
        want_detail = (int)((float)content_w * gs_lay.detail_frac[gs_tab] + 0.5f);
        want_detail = Q_clip(want_detail, gs_font_w * 10, content_w * 2 / 3);
        if (content_w - want_detail < gs_font_w * 20)
            want_detail = 0;
    }
    gs_detail_w = want_detail;
    gs_detail_x = content_x + content_w - want_detail;
    gs_split_x  = want_detail ? gs_detail_x - gs_split_w - 2 : 0;

    gs_list_x = content_x;
    gs_list_w = content_w - (want_detail ? want_detail + gs_split_w + 4 : 0);

    /* A table gets a header row above the rows; a plain list does not. */
    gs_hdr_y  = list_top;
    gs_list_y = gs_tab_is_table(gs_tab) ? list_top + gs_row_h : list_top;
    gs_list_h = gs_win_y + gs_win_h - gs_pad - gs_list_y;
    if (gs_list_h < gs_row_h) gs_list_h = gs_row_h;
    gs_visible_rows = max(1, gs_list_h / gs_row_h);



    gs_grip_x = gs_win_x + gs_win_w - gs_grip;
    gs_grip_y = gs_win_y + gs_win_h - gs_grip;
}

/* ------------------------------------------------------------------ */
/* Row model                                                           */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Columns, grouping and search                                        */
/* ------------------------------------------------------------------ */

#define GS_MAX_DETAIL  (DLI_MAX_PICKUP_TYPES + 64)

static bool gs_tab_is_grouped(gs_tab_t tab)
{
    return tab == GS_TAB_MATCHES || tab == GS_TAB_OPPONENTS ||
           tab == GS_TAB_MAPS    || tab == GS_TAB_SEARCH;
}

static bool gs_tab_is_table(gs_tab_t tab)
{
    return gs_tab_is_grouped(tab) || tab == GS_TAB_MODES;
}

/* The column set for a tab.  Fractions are defaults; a dragged width replaces
 * them and is remembered for as long as the client runs. */
static void gs_build_columns(gs_tab_t tab)
{
    static const gs_col_t matches[] = {
        { "date",   "дата",     0.15f, 0 },
        { "time",   "время",    0.08f, 0 },
        { "map",    "карта",    0.14f, 0 },
        { "mod",    "мод",      0.12f, 0 },
        { "mode",   "режим",    0.12f, 0 },
        { "result", "результат",0.14f, 0 },
        { "f/d",    "фр/см",    0.10f, 1 },
        { "size",   "размер",   0.08f, 1 },
        { "src",    "источник", 0.07f, 0 },
    };
    static const gs_col_t opponents[] = {
        { "player", "игрок",    0.42f, 0 },
        { "met",    "встреч",   0.16f, 1 },
        { "w/l/d",  "п/п/н",    0.22f, 1 },
        { "last",   "последний",0.20f, 0 },
    };
    static const gs_col_t maps[] = {
        { "map",    "карта",    0.34f, 0 },
        { "games",  "матчей",   0.14f, 1 },
        { "w/l/d",  "п/п/н",    0.18f, 1 },
        { "f/d",    "фр/см",    0.16f, 1 },
        { "last",   "последний",0.18f, 0 },
    };
    static const gs_col_t modes[] = {
        { "mode",   "режим",    0.40f, 0 },
        { "games",  "матчей",   0.20f, 1 },
        { "w/l/d",  "п/п/н",    0.20f, 1 },
        { "f/d",    "фр/см",    0.20f, 1 },
    };

    const gs_col_t *src = NULL;
    int n = 0;
    switch (tab) {
    case GS_TAB_MATCHES:
    case GS_TAB_SEARCH:   src = matches;   n = 9; break;
    case GS_TAB_OPPONENTS:src = opponents; n = 4; break;
    case GS_TAB_MAPS:     src = maps;      n = 5; break;
    case GS_TAB_MODES:    src = modes;     n = 4; break;
    default:              gs_num_cols = 0; return;
    }

    gs_layout_load();

    /* A column set that does not fit is a memory error, not a layout one. */
    if (n > GS_MAX_COLS)
        n = GS_MAX_COLS;
    gs_num_cols = n;
    /* A saved proportion set only applies to the column set it was saved for.
     * When the table gains or loses a column the saved widths describe a
     * different table, and restoring them would silently shift every heading
     * off its data. */
    const bool saved_fits = tab < GSL_MAX_TABS && gs_lay.num_col[tab] == n;
    for (int i = 0; i < n; i++) {
        gs_cols[i] = src[i];
        if (saved_fits && gs_lay.col[tab][i] > 0.0f)
            gs_cols[i].frac = gs_lay.col[tab][i];
    }
}

static void gs_layout_columns(void)
{
    int x = gs_list_x;
    int avail = gs_list_w;
    float total = 0.0f;
    for (int i = 0; i < gs_num_cols; i++)
        total += gs_cols[i].frac;
    if (total <= 0.0f)
        total = 1.0f;

    for (int i = 0; i < gs_num_cols; i++) {
        gs_col_x[i] = x;
        int w = (int)((float)avail * gs_cols[i].frac / total);
        if (w < gs_font_w * 3)
            w = gs_font_w * 3;
        x += w;
    }
    gs_col_x[gs_num_cols] = gs_list_x + avail;
}

static int gs_col_w(int i)
{
    if (i < 0 || i >= gs_num_cols)
        return 0;
    int w = gs_col_x[i + 1] - gs_col_x[i];
    return w > 0 ? w : 0;
}

/* Case-insensitive substring, which is what "part of a word" means. */
static bool gs_contains_ci(const char *hay, const char *needle)
{
    if (!needle || !needle[0])
        return true;
    if (!hay || !hay[0])
        return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++)
        if (!Q_stricmpn(p, needle, nl))
            return true;
    return false;
}

/* Everything a match can be searched by: its map, mode, result, source type,
 * the file it came from, and the names on the final table it was decided by.
 * The last one is the only place opponents exist for a client demo. */
static bool gs_row_matches_search(const dli_match_row_t *r, const char *q)
{
    if (!q || !q[0])
        return true;
    bool ru = gs_ru();
    if (gs_contains_ci(r->map, q))
        return true;
    if (gs_contains_ci(r->mod, q))
        return true;
    if (gs_contains_ci(DLI_ModeLabel(r->mode, ru), q))
        return true;
    if (gs_contains_ci(DLI_ModeLabel(r->mode, !ru), q))
        return true;
    if (gs_contains_ci(gs_L_result(r->result), q))
        return true;
    if (gs_contains_ci(DLI_TypeLabel(r->type), q))
        return true;

    const dli_snapshot_t *s = DLI_GetSnapshot();
    if (r->file_index >= 0 && r->file_index < s->num_files) {
        const dli_file_t *f = &s->files[r->file_index];
        if (gs_contains_ci(f->display_filename, q) ||
            gs_contains_ci(f->mod, q) ||
            gs_contains_ci(f->display_path, q))
            return true;
    }
    if (r->epoch_index >= 0 && r->epoch_index < s->num_epochs && s->board_rows) {
        const dli_epoch_t *ep = &s->epochs[r->epoch_index];
        for (int i = 0; i < ep->num_board_rows; i++) {
            int bi = ep->first_board_row + i;
            if (bi < 0 || bi >= s->num_board_rows)
                continue;
            if (gs_contains_ci(s->board_rows[bi].name, q))
                return true;
        }
    }
    return false;
}

static void gs_view_mark_dirty(void)
{
    gs_view_dirty = true;
}

/* ------------------------------------------------------------------ */
/* Persistent layout                                                   */
/* ------------------------------------------------------------------ */

static void gs_layout_load(void)
{
    if (gs_lay_loaded)
        return;
    gs_lay_loaded = true;

    const char *text = cl_game_stats_layout ? cl_game_stats_layout->string : "";
    if (!GSL_Parse(text, &gs_lay) && text && text[0]) {
        /* A layout that does not parse is not partially applied.  Say so once
         * and start from defaults, rather than drawing half a saved table. */
        Com_WPrintf("Game Statistics: saved layout could not be read; "
                    "starting from defaults (game_stats_layout_reset clears it).\n");
    }

    /* One-time migration of the old pixel-width owner.  A width saved at one
     * resolution means nothing at another, so it is converted to a proportion
     * the first time a real content width exists, and the old cvar is then
     * retired to 0 so there is exactly one persistent owner. */
    if (cl_game_stats_detail_w && cl_game_stats_detail_w->integer > 0)
        gs_lay_migrate_detail_w = true;
}

static void gs_layout_store(void)
{
    if (!cl_game_stats_layout)
        return;
    char text[1024];
    GSL_Serialize(&gs_lay, text, sizeof(text));
    Cvar_Set("cl_game_stats_layout", text);
}

static void gs_layout_reset_f(void)
{
    GSL_Defaults(&gs_lay);
    gs_lay_loaded = true;
    gs_lay_migrate_detail_w = false;
    if (cl_game_stats_detail_w)
        Cvar_SetInteger(cl_game_stats_detail_w, 0, FROM_CODE);
    gs_layout_store();
    gs_view_mark_dirty();
    Com_Printf("Game Statistics: layout reset to defaults.\n");
}

static void gs_view_push(gsv_kind_t kind, int mode, int index)
{
    if (gs_view_count >= GS_MAX_VIEW)
        return;
    gs_view_row_t *v = &gs_view[gs_view_count++];
    v->kind  = (uint8_t)kind;
    v->mode  = (int8_t)mode;
    v->count = 0;
    v->index = index;
}

/* Newest first inside a section, which is what someone looking for "the match
 * I just played" expects. */
static int gs_cmp_bucket(const void *pa, const void *pb)
{
    const dli_named_bucket_t *const *a = pa;
    const dli_named_bucket_t *const *b = pb;
    if ((*a)->last_date != (*b)->last_date)
        return (*a)->last_date < (*b)->last_date ? 1 : -1;
    return (*b)->b.count - (*a)->b.count;
}

static void gs_rebuild_view(void)
{
    gs_view_count = 0;
    gs_build_columns(gs_tab);

    if (!gs_tab_is_grouped(gs_tab)) {
        int n = 0;
        switch (gs_tab) {
        case GS_TAB_MODES:   n = DLI_MODE_COUNT; break;
        case GS_TAB_SUMMARY: n = 21 + gs_res.num_pickups; break;
        default:             n = 19; break;      /* Data */
        }
        for (int i = 0; i < n; i++)
            gs_view_push(GSV_DATA, -1, i);
        gs_view_dirty = false;
        return;
    }

    const char *q = (gs_tab == GS_TAB_SEARCH) ? gs_search_buf : "";

    for (int mode = 0; mode < DLI_MODE_COUNT; mode++) {
        int header = gs_view_count;
        int members = 0;
        bool pushed = false;

        if (gs_tab == GS_TAB_MATCHES || gs_tab == GS_TAB_SEARCH) {
            /* gs_res.rows is already sorted newest-first by gs_sort_rows. */
            for (int i = 0; i < gs_res.num_rows; i++) {
                const dli_match_row_t *r = &gs_res.rows[i];
                if (r->mode != mode)
                    continue;
                if (gs_tab == GS_TAB_SEARCH && !gs_row_matches_search(r, q))
                    continue;
                if (!pushed) {
                    gs_view_push(GSV_GROUP, mode, 0);
                    pushed = true;
                }
                members++;
                if (!gs_collapsed[mode])
                    gs_view_push(GSV_DATA, mode, i);
            }
        } else {
            const dli_named_bucket_t *src = (gs_tab == GS_TAB_OPPONENTS)
                                          ? gs_res.opponents : gs_res.maps;
            int count = (gs_tab == GS_TAB_OPPONENTS)
                      ? gs_res.num_opponents : gs_res.num_maps;

            const dli_named_bucket_t *pick[DLI_MAX_LIST_ROWS];
            int np = 0;
            for (int i = 0; i < count && np < DLI_MAX_LIST_ROWS; i++)
                if (src[i].mode == mode)
                    pick[np++] = &src[i];
            if (np > 1)
                qsort(pick, (size_t)np, sizeof(pick[0]), gs_cmp_bucket);

            for (int i = 0; i < np; i++) {
                if (!pushed) {
                    gs_view_push(GSV_GROUP, mode, 0);
                    pushed = true;
                }
                members++;
                if (!gs_collapsed[mode])
                    gs_view_push(GSV_DATA, mode, (int)(pick[i] - src));
            }
        }

        if (pushed)
            gs_view[header].count = (int16_t)members;
    }

    gs_view_dirty = false;
}

static void gs_view_ensure(void)
{
    if (gs_view_dirty)
        gs_rebuild_view();
}

static void gs_size_short(char *out, size_t n, int64_t bytes)
{
    if (bytes <= 0) { Q_strlcpy(out, "-", n); return; }
    if (bytes >= 1024 * 1024)
        Q_snprintf(out, n, "%.1fM", (double)bytes / (1024.0 * 1024.0));
    else
        Q_snprintf(out, n, "%.0fK", (double)bytes / 1024.0);
}

static void gs_date_short(char *out, size_t n, int64_t when)
{
    if (when <= 0) { Q_strlcpy(out, "-", n); return; }
    struct tm lt;
    time_t tt = (time_t)when;
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    Q_snprintf(out, n, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1,
               lt.tm_mday);
}

/* The file behind the selected row, or NULL when the row is not a match.
 * Used by the detail pane and by playback, so they can never disagree about
 * which demo is selected. */
static const dli_file_t *gs_selected_file(const dli_match_row_t **out_row)
{
    if (out_row)
        *out_row = NULL;
    if (gs_tab != GS_TAB_MATCHES && gs_tab != GS_TAB_SEARCH)
        return NULL;
    gs_view_ensure();
    if (gs_selected < 0 || gs_selected >= gs_view_count)
        return NULL;
    const gs_view_row_t *v = &gs_view[gs_selected];
    if (v->kind != GSV_DATA || v->index < 0 || v->index >= gs_res.num_rows)
        return NULL;
    const dli_match_row_t *r = &gs_res.rows[v->index];
    if (out_row)
        *out_row = r;
    const dli_snapshot_t *s = DLI_GetSnapshot();
    if (r->file_index < 0 || r->file_index >= s->num_files)
        return NULL;
    return &s->files[r->file_index];
}

/* What the selected row IS.  Each tab answers with what it actually holds;
 * nothing here is derived from something the facts do not carry. */
/* ------------------------------------------------------------------ */
/* Detail pane                                                         */
/*                                                                     */
/* The pane exists to say something the row cannot.  Repeating the row  */
/* in a narrow column is worse than showing nothing, so every kind here */
/* adds provenance, history or the table the result came from.  It      */
/* never derives a result itself: DLI_BuildDetail owns those semantics, */
/* the same walk the tab was built from.                               */
/* ------------------------------------------------------------------ */

static cvar_t *cl_duel_summary;
static struct { int y, ms; } duel_jump[2];
static dli_detail_t gs_detail;
static bool     gs_detail_valid;
static int      gs_detail_sig_tab = -1;
static int      gs_detail_sig_sel = -1;
static int      gs_detail_sig_kind = -1;
static char     gs_detail_sig_key[MAX_QPATH];
static unsigned gs_detail_sig_gen = (unsigned)-1;

/* Where each recent row was drawn, so a click lands on the row a person is
 * looking at rather than on an index computed twice. */
static int      gs_detail_recent_y[DLI_DETAIL_RECENT_MAX];
static int      gs_detail_recent_h;
static int      gs_detail_recent_x, gs_detail_recent_w;
static int      gs_detail_recent_n;

static void gs_detail_invalidate(void)
{
    gs_detail_valid = false;
    gs_detail_sig_sel = -1;
    gs_detail_sig_kind = -1;
    gs_detail_scroll = 0;
    gs_detail_lines = 0;
}

/* What the current selection asks the pane for. */
static dli_detail_kind_t gs_detail_kind_for(const gs_view_row_t *v,
                                            const char **key, int *mode,
                                            int *row_index)
{
    *key = NULL;
    *mode = -1;
    *row_index = -1;
    if (!v)
        return DLI_DETAIL_NONE;

    if (v->kind == GSV_GROUP) {
        /* A section header describes its mode, not the keyboard. */
        *mode = v->mode;
        return DLI_DETAIL_MODE;
    }

    switch (gs_tab) {
    case GS_TAB_MATCHES:
    case GS_TAB_SEARCH:
        if (v->index < 0 || v->index >= gs_res.num_rows)
            return DLI_DETAIL_NONE;
        *row_index = v->index;
        return DLI_DETAIL_MATCH;
    case GS_TAB_OPPONENTS:
        if (v->index < 0 || v->index >= gs_res.num_opponents)
            return DLI_DETAIL_NONE;
        *key = gs_res.opponents[v->index].key;
        *mode = gs_res.opponents[v->index].mode;
        return DLI_DETAIL_OPPONENT;
    case GS_TAB_MAPS:
        if (v->index < 0 || v->index >= gs_res.num_maps)
            return DLI_DETAIL_NONE;
        *key = gs_res.maps[v->index].key;
        *mode = gs_res.maps[v->index].mode;
        return DLI_DETAIL_MAP;
    case GS_TAB_MODES:
        *mode = v->index;
        return DLI_DETAIL_MODE;
    default:
        return DLI_DETAIL_NONE;
    }
}

/* Build at most once per selection change.  A corpus walk per frame would be
 * a draw path doing a query, which is exactly what this module refuses to be. */
static void gs_detail_ensure(void)
{
    gs_view_ensure();
    const gs_view_row_t *v = (gs_selected >= 0 && gs_selected < gs_view_count)
                           ? &gs_view[gs_selected] : NULL;

    const char *key;
    int mode, row_index;
    dli_detail_kind_t kind = gs_detail_kind_for(v, &key, &mode, &row_index);

    const dli_snapshot_t *s = DLI_GetSnapshot();
    unsigned gen = s ? s->generation : (unsigned)-1;

    if (gs_detail_valid &&
        gs_detail_sig_tab == gs_tab &&
        gs_detail_sig_sel == gs_selected &&
        gs_detail_sig_kind == (int)kind &&
        gs_detail_sig_gen == gen &&
        !strcmp(gs_detail_sig_key, key ? key : ""))
        return;

    gs_detail_sig_tab = gs_tab;
    gs_detail_sig_sel = gs_selected;
    gs_detail_sig_kind = (int)kind;
    gs_detail_sig_gen = gen;
    Q_strlcpy(gs_detail_sig_key, key ? key : "", sizeof(gs_detail_sig_key));
    gs_detail_scroll = 0;

    memset(&gs_detail, 0, sizeof(gs_detail));
    gs_detail_valid = false;
    if (kind == DLI_DETAIL_NONE || !s)
        return;

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet(cl_game_stats_names ? cl_game_stats_names->string : "",
                          Cvar_VariableString("name"), &q.aliases);
    q.cutoff = DLI_LocalCalendarCutoff(cl_game_stats_days
                                       ? cl_game_stats_days->integer : 7);
    q.min_size = DLI_MinDemoSizeBytes();
    q.intro_projection = false;

    gs_detail_valid = DLI_BuildDetail(s, &q, &gs_res, kind, key, mode,
                                      row_index, &gs_detail);
}

/* The triple a bucket carries depends on the mode it was played in.  Saying
 * "losses" for an FFA match the player merely finished below someone in is the
 * exact misstatement this labelling exists to prevent. */
static void gs_relation_labels(int relation, bool ru,
                               const char **w, const char **l, const char **d)
{
    switch (relation) {
    case DLI_REL_HEAD_TO_HEAD:
        *w = ru ? "побед"  : "wins";
        *l = ru ? "поражений" : "losses";
        *d = ru ? "ничьих" : "draws";
        return;
    case DLI_REL_PLACED:
        *w = ru ? "выше"  : "above";
        *l = ru ? "ниже"  : "below";
        *d = ru ? "вровень" : "level";
        return;
    case DLI_REL_TEAM:
        *w = ru ? "побед команды" : "team wins";
        *l = ru ? "поражений команды" : "team losses";
        *d = ru ? "ничьих команды" : "team draws";
        return;
    default:
        *w = ru ? "неизвестно" : "unknown";
        *l = *w;
        *d = *w;
        return;
    }
}

static const char *gs_relation_title(int relation, bool ru)
{
    switch (relation) {
    case DLI_REL_HEAD_TO_HEAD: return ru ? "личный счёт" : "head to head";
    case DLI_REL_PLACED:       return ru ? "место относительно него"
                                         : "placing against them";
    case DLI_REL_TEAM:         return ru ? "результат команды" : "team result";
    default:                   return ru ? "отношение не установлено"
                                         : "relation not established";
    }
}

static const char *gs_reason_label(int reason, bool ru)
{
    switch (reason) {
    case DLI_RR_NO_FINAL_SCOREBOARD:
        return ru ? "финальной таблицы не было" : "no final table";
    case DLI_RR_UNSUPPORTED_SCOREBOARD:
        return ru ? "таблица незнакомого мода" : "unrecognised table";
    case DLI_RR_TRUNCATED_SCOREBOARD:
        return ru ? "таблица пришла обрезанной" : "table arrived cut";
    case DLI_RR_AMBIGUOUS_ROW_IDENTITY:
        return ru ? "строку нельзя привязать однозначно" : "ambiguous row";
    case DLI_RR_INCOMPLETE_SCOREBOARD:
        return ru ? "таблица неполная" : "incomplete table";
    case DLI_RR_SCORE_CONFLICT:
        return ru ? "счёт противоречив" : "conflicting scores";
    case DLI_RR_STALE_SCOREBOARD:
        return ru ? "таблица от прошлого матча" : "stale table";
    default:
        return ru ? "прочее" : "other";
    }
}

typedef struct {
    char line[GS_MAX_DETAIL][200];
    int  n;
    int  jump_line[2];
    int  recent_first;      /* first line index that is a recent row */
} gs_detail_text_t;

static void gs_dl(gs_detail_text_t *t, const char *fmt, ...) q_printf(2, 3);
static void gs_dl(gs_detail_text_t *t, const char *fmt, ...)
{
    if (t->n >= GS_MAX_DETAIL)
        return;
    va_list ap;
    va_start(ap, fmt);
    Q_vsnprintf(t->line[t->n], sizeof(t->line[0]), fmt, ap);
    va_end(ap);
    t->n++;
}

static int gs_pickup_count(const dli_snapshot_t *s,const dli_part_t *p,const char *name)
{
    if (!p || !p->score_authoritative || p->first_pickup_fact<0) return -1;
    int count=0, index=p->first_pickup_fact;
    for (int j=0;j<s->num_pickup_facts && index>=0;j++) {
        if (index>=s->num_pickup_facts) return -1;
        const dli_pickup_fact_t *f=&s->pickup_facts[index];
        if (!Q_stricmp(f->name,name)) count+=f->count;
        index=f->next;
    }
    return count;
}

static void gs_compare(gs_detail_text_t *t,const char *title,int a,int b,bool smaller)
{
    if (a<0 && b<0) return;
    char x[24]="--",y[24]="--";
    if (a>=0) Q_snprintf(x,sizeof(x),"%d",a);
    if (b>=0) Q_snprintf(y,sizeof(y),"%d",b);
    int lead=(a<0 || b<0 || a==b) ? 0 : (a>b ? 1 : -1)*(smaller ? -1 : 1);
    gs_dl(t,"%5s %s %s %s %s",x,lead==1 ? "<" : " ",title,lead==-1 ? ">" : " ",y);
}

/* Never manufacture a second POV from a DM2 or rank a spectator as a
 * participant. Use the final table alone when it is the only evidence. */
static void gs_duel(gs_detail_text_t *t,const dli_match_row_t *r,bool ru)
{
    if (!cl_duel_summary->integer || r->mode!=DLI_MODE_DUEL) return;
    const dli_snapshot_t *s=DLI_GetSnapshot();
    if (!s || r->epoch_index<0 || r->epoch_index>=s->num_epochs) return;
    const dli_epoch_t *e=&s->epochs[r->epoch_index];
    if (e->first_part<0 || e->num_parts<0 || e->num_parts>s->num_parts-e->first_part) return;
    const dli_part_t *p[2]={NULL,NULL};
    const char *names[2]={NULL,NULL};
    int n=0;
    for (int i=0;i<e->num_parts;i++) {
        const dli_part_t *a=&s->parts[e->first_part+i];
        if (a->track_index<0 || a->track_index>=s->num_tracks) continue;
        const dli_track_t *track=&s->tracks[a->track_index];
        if (track->chase_spectator || (!a->active_in_epoch && !a->rank_from_scoreboard && !a->kills && !a->deaths)) continue;
        if (n==2) return;
        p[n]=a;
        names[n]=track->alias_count ? track->aliases[0] : "?";
        n++;
    }
    if (n<2) {
        if (gs_detail.num_board==2) {
            gs_dl(t,"%s  %d / %d  %s",gs_detail.board[0].name,gs_detail.board[0].score,
                  gs_detail.board[1].score,gs_detail.board[1].name);
            gs_dl(t,"%s",ru ? "Нет данных второй камеры" : "Second POV unavailable");
        }
        return;
    }
    gs_dl(t,"%s  /  %s",names[0],names[1]);
    if (p[0]->rank_from_scoreboard && p[1]->rank_from_scoreboard) {
        int a=p[0]->rank_score,b=p[1]->rank_score;
        gs_dl(t,"%5d %s %s %s %d",a,a>b ? "<" : " ",ru ? "счёт" : "score",b>a ? ">" : " ",b);
    }
    if (p[0]->kills || p[1]->kills || p[0]->deaths || p[1]->deaths) {
        gs_compare(t,ru ? "фраги" : "frags",p[0]->kills,p[1]->kills,false);
        gs_compare(t,ru ? "смерти" : "deaths",p[0]->deaths,p[1]->deaths,true);
        gs_compare(t,ru ? "серия" : "streak",p[0]->best_streak,p[1]->best_streak,false);
    }
    static const char *const pickups[]={"Mega Health","Body Armor","Combat Armor","Jacket Armor"};
    static const char *const short_name[]={"MH","RA","YA","GA"};
    for (size_t i=0;i<q_countof(pickups);i++)
        gs_compare(t,short_name[i],gs_pickup_count(s,p[0],pickups[i]),gs_pickup_count(s,p[1],pickups[i]),false);
    for (int i=0;i<2;i++) {
        if (p[i]->best_streak<2 || p[i]->best_streak_ms<0) continue;
        int sec=p[i]->best_streak_ms/1000;
        t->jump_line[i]=t->n+1;
        duel_jump[i].ms=p[i]->best_streak_ms;
        gs_dl(t,"> %02d:%02d  %s  x%d",sec/60,sec%60,names[i],p[i]->best_streak);
    }
}

static void gs_detail_recent_lines(gs_detail_text_t *t, bool ru, bool relation)
{
    if (!gs_detail.num_recent)
        return;
    gs_dl(t, "%s", ru ? "последние матчи:" : "recent matches:");
    t->recent_first = t->n;
    for (int i = 0; i < gs_detail.num_recent && t->n < GS_MAX_DETAIL; i++) {
        const dli_detail_recent_t *r = &gs_detail.recent[i];
        char d[32];
        gs_date_short(d, sizeof(d), r->date);
        const char *verdict;
        if (relation) {
            const char *w, *l, *dr;
            gs_relation_labels(gs_detail.relation, ru, &w, &l, &dr);
            switch (r->relation_outcome) {
            case DLI_RESULT_WIN:  verdict = w;  break;
            case DLI_RESULT_LOSS: verdict = l;  break;
            case DLI_RESULT_DRAW: verdict = dr; break;
            default: verdict = ru ? "?" : "?";  break;
            }
        } else {
            verdict = gs_L_result(r->result);
        }
        gs_dl(t, "  %s %-8s %s", d, r->map, verdict);
    }
}

/* Why THIS match has no result.  Exactly one primary reason is recorded per
 * epoch, so the pane can be specific instead of saying "unknown" twice. */
static const char *gs_detail_reason_text(bool ru)
{
    for (int i = 1; i < DLI_RR_COUNT; i++)
        if (gs_detail.reasons[i])
            return gs_reason_label(i, ru);
    return ru ? "не установлено" : "not established";
}

static void gs_detail_combat_items(gs_detail_text_t *t, bool ru)
{
    dli_weapon_t favorite = DLI_WEAPON_UNKNOWN;
    dli_weapon_t deadliest = DLI_WEAPON_UNKNOWN;
    int favorite_n = 0, deadliest_n = 0;
    for (int w = DLI_WEAPON_UNKNOWN + 1; w < DLI_WEAPON_COUNT; w++) {
        if (gs_detail.weapons[w].kills > favorite_n) {
            favorite = (dli_weapon_t)w;
            favorite_n = gs_detail.weapons[w].kills;
        }
        if (gs_detail.weapons[w].deaths > deadliest_n) {
            deadliest = (dli_weapon_t)w;
            deadliest_n = gs_detail.weapons[w].deaths;
        }
    }
    if (favorite_n > 0)
        gs_dl(t, "%s: %s (%d)", ru ? "любимое оружие" : "favorite weapon",
              DLI_WeaponLabel(favorite, ru), favorite_n);
    if (deadliest_n > 0)
        gs_dl(t, "%s: %s (%d)", ru ? "чаще убивало" : "killed you most",
              DLI_WeaponLabel(deadliest, ru), deadliest_n);

    if (gs_detail.pickups_total <= 0)
        return;
    gs_dl(t, "%s: %d", ru ? "подобрано предметов" : "items picked up",
          gs_detail.pickups_total);
    for (int i = 0; i < gs_detail.num_pickups && t->n < GS_MAX_DETAIL; i++)
        gs_dl(t, "  %-28s %d", gs_detail.pickups[i].name,
              gs_detail.pickups[i].count);
    if (gs_detail.pickup_types_truncated)
        gs_dl(t, "%s: %d", ru ? "типов не показано" : "item types omitted",
              gs_detail.pickup_types_truncated);
}

static void gs_draw_detail(int x, int y, int w, int a, int font_pic, bool ru)
{
    static gs_detail_text_t t;
    memset(&t, 0, sizeof(t));
    t.recent_first = -1;
    duel_jump[0].y=duel_jump[1].y=-100000;

    gs_view_ensure();
    gs_detail_ensure();

    const gs_view_row_t *v = (gs_selected >= 0 && gs_selected < gs_view_count)
                           ? &gs_view[gs_selected] : NULL;

    gs_detail_recent_n = 0;
    for (int i = 0; i < DLI_DETAIL_RECENT_MAX; i++)
        gs_detail_recent_y[i] = -100000;

    if (!v) {
        gs_dl(&t, "%s", ru ? "Выделенная строка" : "Selected row");
        gs_dl(&t, "%s", ru ? "(ничего не выбрано)" : "(nothing selected)");
    } else if (!gs_detail_valid) {
        gs_dl(&t, "%s", ru ? "Подробности недоступны" : "No detail available");
    } else switch (gs_detail.kind) {

    case DLI_DETAIL_MATCH: {
        const dli_match_row_t *r = &gs_detail.match;
        char d[32], sz[24];
        gs_date_short(d, sizeof(d), r->date);
        gs_size_short(sz, sizeof(sz), r->file_size);
        gs_dl(&t, "%s  %s", d, r->map);
        gs_duel(&t,r,ru);
        gs_dl(&t, "%s: %s", ru ? "результат" : "result",
              gs_L_result(r->result));
        gs_dl(&t, "%s: %s", ru ? "откуда известен" : "provenance",
              r->result_conf == DLI_CONF_AUTHORITATIVE
                ? (ru ? "финальная таблица матча" : "the match's final table")
                : gs_detail_reason_text(ru));
        gs_dl(&t, "%s: %s / %s", ru ? "режим / мод" : "mode / mod",
              DLI_ModeLabel(r->mode, ru), r->mod[0] ? r->mod : "baseq2");
        if (gs_detail.duration_ms > 0) {
            int secs = gs_detail.duration_ms / 1000;
            gs_dl(&t, "%s: %d:%02d", ru ? "длительность" : "duration",
                  secs / 60, secs % 60);
        }
        gs_dl(&t, "%s: %d / %d", ru ? "фраги / смерти" : "frags / deaths",
              r->frags, r->deaths);
        gs_dl(&t, "%s: %d", ru ? "штрафы очков" : "score penalties",
              r->penalties);
        gs_detail_combat_items(&t, ru);
        gs_dl(&t, "%s: %s", ru ? "размер демки" : "demo size", sz);

        if (gs_detail.num_board) {
            gs_dl(&t, "%s", ru ? "финальная таблица:" : "final table:");
            for (int i = 0; i < gs_detail.num_board && t.n < GS_MAX_DETAIL - 2; i++)
                gs_dl(&t, "  %-16s %d", gs_detail.board[i].name,
                      gs_detail.board[i].score);
        }
        if (gs_detail.board_names_unknown)
            gs_dl(&t, "%s", ru ? "  (часть строк без имени)"
                               : "  (some rows carry no name)");

        const dli_snapshot_t *s = DLI_GetSnapshot();
        if (s && r->file_index >= 0 && r->file_index < s->num_files) {
            const dli_file_t *f = &s->files[r->file_index];
            gs_dl(&t, "%s: %s", ru ? "файл" : "file",
                  f->display_filename ? f->display_filename : "?");
            /* The exact path playback will use, and the mod it lives under.
             * "Couldn't open demo" was a demo sitting in another game dir; the
             * pane should let you see that before you press anything. */
            const char *path = f->vfs_path && f->vfs_path[0] ? f->vfs_path
                             : (f->rel_path ? f->rel_path : NULL);
            if (path)
                gs_dl(&t, "%s: %s/%s", ru ? "путь" : "path",
                      f->game_dir && f->game_dir[0] ? f->game_dir : "baseq2",
                      path);
            gs_dl(&t, "%s", ru ? "двойной клик или «проиграть» запустит демку"
                               : "double click, or Play, starts this demo");
        }
        break;
    }

    case DLI_DETAIL_OPPONENT: {
        const char *lw, *ll, *ld;
        gs_relation_labels(gs_detail.relation, ru, &lw, &ll, &ld);
        char first[32], last[32];
        gs_date_short(first, sizeof(first), gs_detail.first_date);
        gs_date_short(last, sizeof(last), gs_detail.last_date);
        gs_dl(&t, "%s", gs_detail.key);
        gs_dl(&t, "%s: %s", ru ? "режим" : "mode",
              DLI_ModeLabel((dli_mode_t)gs_detail.mode, ru));
        gs_dl(&t, "%s: %d", ru ? "встреч" : "meetings", gs_detail.agg.count);
        gs_dl(&t, "%s", gs_relation_title(gs_detail.relation, ru));
        gs_dl(&t, "  %d %s, %d %s, %d %s",
              gs_detail.agg.wins, lw, gs_detail.agg.losses, ll,
              gs_detail.agg.draws, ld);
        if (gs_detail.unknown)
            gs_dl(&t, "  %d %s", gs_detail.unknown,
                  ru ? "без установленного отношения" : "with no relation");
        gs_dl(&t, "%s: %s … %s", ru ? "первая и последняя" : "first and last",
              first, last);
        if (gs_detail.num_names) {
            gs_dl(&t, "%s:", ru ? "общие карты" : "maps shared");
            for (int i = 0; i < gs_detail.num_names && t.n < GS_MAX_DETAIL - 2; i++)
                gs_dl(&t, "  %-10s %d", gs_detail.names[i],
                      gs_detail.name_count[i]);
        }
        gs_detail_recent_lines(&t, ru, true);
        break;
    }

    case DLI_DETAIL_MAP: {
        char first[32], last[32];
        gs_date_short(first, sizeof(first), gs_detail.first_date);
        gs_date_short(last, sizeof(last), gs_detail.last_date);
        gs_dl(&t, "%s", gs_detail.key);
        gs_dl(&t, "%s: %d  (%s %d, %s %d)", ru ? "матчей" : "matches",
              gs_detail.agg.count,
              ru ? "решённых" : "decided",
              gs_detail.agg.count - gs_detail.unknown,
              ru ? "без результата" : "unknown", gs_detail.unknown);
        gs_dl(&t, "%s: %d / %d / %d",
              ru ? "победы / поражения / ничьи" : "wins / losses / draws",
              gs_detail.agg.wins, gs_detail.agg.losses, gs_detail.agg.draws);
        gs_dl(&t, "%s: %d / %d", ru ? "фраги / смерти" : "frags / deaths",
              gs_detail.agg.frags, gs_detail.agg.deaths);
        gs_dl(&t, "%s: %s … %s", ru ? "первый и последний" : "first and last",
              first, last);
        int shown = 0;
        for (int m = 0; m < DLI_MODE_COUNT && t.n < GS_MAX_DETAIL - 2; m++) {
            if (!gs_detail.modes_seen[m])
                continue;
            if (!shown++)
                gs_dl(&t, "%s:", ru ? "режимы" : "modes seen");
            gs_dl(&t, "  %-14s %d", DLI_ModeLabel((dli_mode_t)m, ru),
                  gs_detail.modes_seen[m]);
        }
        gs_detail_recent_lines(&t, ru, false);
        break;
    }

    case DLI_DETAIL_MODE: {
        gs_dl(&t, "%s", DLI_ModeLabel((dli_mode_t)gs_detail.mode, ru));
        gs_dl(&t, "%s: %d  (%s %d, %s %d)", ru ? "матчей" : "matches",
              gs_detail.agg.count,
              ru ? "решённых" : "decided",
              gs_detail.agg.count - gs_detail.unknown,
              ru ? "без результата" : "unknown", gs_detail.unknown);
        gs_dl(&t, "%s: %d / %d / %d",
              ru ? "победы / поражения / ничьи" : "wins / losses / draws",
              gs_detail.agg.wins, gs_detail.agg.losses, gs_detail.agg.draws);
        gs_dl(&t, "%s: %d / %d", ru ? "фраги / смерти" : "frags / deaths",
              gs_detail.agg.frags, gs_detail.agg.deaths);
        int shown = 0;
        for (int i = 1; i < DLI_RR_COUNT && t.n < GS_MAX_DETAIL - 2; i++) {
            if (!gs_detail.reasons[i])
                continue;
            if (!shown++)
                gs_dl(&t, "%s:", ru ? "почему без результата"
                                    : "why results are unknown");
            gs_dl(&t, "  %-24s %d", gs_reason_label(i, ru),
                  gs_detail.reasons[i]);
        }
        if (gs_detail.num_names) {
            gs_dl(&t, "%s:", ru ? "чаще всего карты" : "most played maps");
            for (int i = 0; i < gs_detail.num_names && t.n < GS_MAX_DETAIL - 2; i++)
                gs_dl(&t, "  %-10s %d", gs_detail.names[i],
                      gs_detail.name_count[i]);
        }
        gs_detail_recent_lines(&t, ru, false);
        break;
    }

    default:
        gs_dl(&t, "%s", ru ? "(нечего показать)" : "(nothing to show)");
        break;
    }

    gs_detail_lines = t.n;
    gs_detail_visible = max(1, (gs_list_y + gs_list_h - y) / gs_row_h);
    gs_detail_scroll = Q_clip(gs_detail_scroll, 0,
                              max(0, t.n - gs_detail_visible));

    /* Remember where the VISIBLE recent rows landed so a click can open the
     * line the user sees after scrolling the detail pane. */
    gs_detail_recent_x = x;
    gs_detail_recent_w = w;
    gs_detail_recent_h = gs_row_h;
    if (t.recent_first >= 0) {
        for (int i = 0; i < gs_detail.num_recent &&
                        t.recent_first + i < t.n &&
                        i < DLI_DETAIL_RECENT_MAX; i++) {
            int line = t.recent_first + i;
            if (line < gs_detail_scroll ||
                line >= gs_detail_scroll + gs_detail_visible)
                continue;
            gs_detail_recent_y[i] = y + (line - gs_detail_scroll) * gs_row_h;
            gs_detail_recent_n = max(gs_detail_recent_n, i + 1);
        }
    }

    for (int row = 0; row < gs_detail_visible; row++) {
        int i = gs_detail_scroll + row;
        if (i >= t.n)
            break;
        if (!t.line[i][0])
            continue;
        uint32_t c = (i == 0) ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(236, 242, 255, 255))
                              : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(200, 208, 228, 255));
        if (t.recent_first >= 0 && i >= t.recent_first)
            c = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(178, 196, 226, 255));
        for (int k=0;k<2;k++) if (t.jump_line[k]==i+1) {
            duel_jump[k].y=y+row*gs_row_h;
            c=MenuColors_Get(MENU_COLOR_WINDOW_ACCENT,gs_color(109,215,243,255));
        }
        gs_text(x, y + row * gs_row_h + (gs_row_h - gs_font_h) / 2, w, t.line[i],
                c, font_pic);
    }
    (void)a;
}

static int gs_row_count(void)
{
    gs_view_ensure();
    return gs_view_count;
}

static void gs_pct(char *out, size_t n, int part, int total)
{
    /* A rate with no denominator is not 0% and not 100% — it does not exist. */
    if (total <= 0)
        Q_snprintf(out, n, "%s", gs_ru() ? "нет данных" : "no data");
    else
        Q_snprintf(out, n, "%.1f%%", (double)part * 100.0 / (double)total);
}

static void gs_summary_row(int i, char *label, size_t ln, char *value, size_t vn)
{
    bool ru = gs_ru();
    const dli_stats_result_t *r = &gs_res;
    char tmp[64];

    label[0] = value[0] = 0;
    switch (i) {
    case 0:
        Q_strlcpy(label, ru ? "Реальные матчи" : "Real matches", ln);
        Q_snprintf(value, vn, "%d", r->real_matches); break;
    case 1:
        Q_strlcpy(label, ru ? "Победы / поражения / ничьи" : "Wins / losses / draws", ln);
        Q_snprintf(value, vn, "%d / %d / %d", r->wins, r->losses, r->draws); break;
    case 2:
        Q_strlcpy(label, ru ? "Не засчитано без финала"
                            : "No final result (not matches)", ln);
        Q_snprintf(value, vn, "%d", r->unresolved_candidates); break;
    case 3:
        Q_strlcpy(label, ru ? "Процент побед" : "Win rate", ln);
        gs_pct(tmp, sizeof(tmp), r->wins, r->real_matches);
        Q_strlcpy(value, tmp, vn); break;
    case 4:
        Q_strlcpy(label, ru ? "Фраги" : "Frags earned", ln);
        Q_snprintf(value, vn, "%d", r->frags); break;
    case 5:
        Q_strlcpy(label, ru ? "Штрафы очков" : "Score penalties", ln);
        Q_snprintf(value, vn, "%d", r->penalties); break;
    case 6:
        Q_strlcpy(label, ru ? "Изменение счёта" : "Final score delta", ln);
        Q_snprintf(value, vn, "%d", r->score_delta); break;
    case 7:
        Q_strlcpy(label, ru ? "Убийства / смерти" : "Kills / deaths", ln);
        Q_snprintf(value, vn, "%d / %d", r->kills, r->deaths); break;
    case 8:
        Q_strlcpy(label, "K/D", ln);
        if (r->deaths > 0) Q_snprintf(value, vn, "%.2f", (double)r->kills / (double)r->deaths);
        else               Q_strlcpy(value, ru ? "нет смертей" : "no deaths", vn);
        break;
    case 9:
        Q_strlcpy(label, ru ? "Зафиксированные сеансы" : "Observed sessions", ln);
        Q_snprintf(value, vn, "%d", r->observed_sessions); break;
    case 10:
        Q_strlcpy(label, ru ? "  (включая тесты и наблюдение; не входят в матчи)"
                            : "  (incl. test/spectate visits; never a match denominator)", ln);
        break;
    case 11:
        Q_strlcpy(label, ru ? "Наблюдение" : "Spectated epochs", ln);
        Q_snprintf(value, vn, "%d", r->spectated_epochs); break;
    case 12:
        Q_strlcpy(label, ru ? "Только разминка" : "Warmup-only epochs", ln);
        Q_snprintf(value, vn, "%d", r->warmup_epochs); break;
    case 13:
        Q_strlcpy(label, ru ? "Не подтверждено" : "Unverifiable epochs", ln);
        Q_snprintf(value, vn, "%d", r->unverifiable_epochs); break;
    case 14:
        Q_strlcpy(label, ru ? "Неоднозначная личность" : "Ambiguous identity", ln);
        Q_snprintf(value, vn, "%d", r->ambiguous_epochs); break;
    case 15: {
        Q_strlcpy(label, ru ? "Любимая карта" : "Favourite map", ln);
        int best = 0; const char *key = NULL;
        /* Buckets are per mode now, so the favourite MAP is their sum: the
         * best (map, mode) pair is a different question. */
        for (int m = 0; m < r->num_maps; m++) {
            int total = 0;
            for (int j = 0; j < r->num_maps; j++)
                if (!Q_stricmp(r->maps[j].key, r->maps[m].key))
                    total += r->maps[j].b.count;
            if (total > best) { best = total; key = r->maps[m].key; }
        }
        Q_snprintf(value, vn, "%s", key ? key : (ru ? "нет данных" : "no data"));
        break;
    }
    case 16: {
        Q_strlcpy(label, ru ? "Любимый режим" : "Favourite mode", ln);
        int best = 0; dli_mode_t mode = DLI_MODE_UNKNOWN;
        for (int m = 0; m < DLI_MODE_COUNT; m++)
            if (r->modes[m].count > best) { best = r->modes[m].count; mode = (dli_mode_t)m; }
        Q_snprintf(value, vn, "%s", best ? DLI_ModeLabel(mode, ru)
                                         : (ru ? "нет данных" : "no data"));
        break;
    }
    case 17:
        Q_strlcpy(label, ru ? "Источники" : "Source formats", ln);
        Q_snprintf(value, vn, "DM2 %d / MVD2 %d", r->dm2_epochs, r->mvd2_epochs);
        break;
    case 18: {
        Q_strlcpy(label, ru ? "Любимое оружие для убийств"
                            : "Favourite killing weapon", ln);
        int best = 0; dli_weapon_t weapon = DLI_WEAPON_UNKNOWN;
        for (int w = DLI_WEAPON_UNKNOWN + 1; w < DLI_WEAPON_COUNT; w++)
            if (r->weapons[w].kills > best) {
                best = r->weapons[w].kills; weapon = (dli_weapon_t)w;
            }
        if (best)
            Q_snprintf(value, vn, "%s (%d)", DLI_WeaponLabel(weapon, ru), best);
        else
            Q_strlcpy(value, ru ? "нет данных" : "no data", vn);
        break;
    }
    case 19: {
        Q_strlcpy(label, ru ? "Чаще всего убивало тебя"
                            : "Killed you most often", ln);
        int best = 0; dli_weapon_t weapon = DLI_WEAPON_UNKNOWN;
        for (int w = DLI_WEAPON_UNKNOWN + 1; w < DLI_WEAPON_COUNT; w++)
            if (r->weapons[w].deaths > best) {
                best = r->weapons[w].deaths; weapon = (dli_weapon_t)w;
            }
        if (best)
            Q_snprintf(value, vn, "%s (%d)", DLI_WeaponLabel(weapon, ru), best);
        else
            Q_strlcpy(value, ru ? "нет данных" : "no data", vn);
        break;
    }
    case 20:
        Q_strlcpy(label, ru ? "Всего подборов предметов" : "All item pickups", ln);
        Q_snprintf(value, vn, "%d", r->pickups_total);
        break;
    default: {
        int item = i - 21;
        if (item >= 0 && item < r->num_pickups) {
            Q_strlcpy(label, r->pickups[item].name, ln);
            Q_snprintf(value, vn, "%d", r->pickups[item].count);
        }
        break;
    }
    }
}

static void gs_data_row(int i, char *label, size_t ln, char *value, size_t vn)
{
    bool ru = gs_ru();
    const dli_stats_result_t *r = &gs_res;
    const dli_snapshot_t *s = DLI_GetSnapshot();
    dli_progress_t pr = DLI_GetProgress();

    label[0] = value[0] = 0;
    switch (i) {
    case 0: Q_strlcpy(label, ru ? "Файлов в каталоге" : "Catalog files", ln);
            Q_snprintf(value, vn, "%d", s->stat_discovered); break;
    case 1: Q_strlcpy(label, ru ? "Пригодны для статистики" : "Statistics-eligible", ln);
            Q_snprintf(value, vn, "%d", s->stat_eligible); break;
    case 2: Q_strlcpy(label, ru ? "Метаданные: повторно / разобрано" : "Metadata reused / parsed", ln);
            Q_snprintf(value, vn, "%d / %d", s->stat_meta_reused, s->stat_meta_parsed); break;
    case 3: Q_strlcpy(label, ru ? "Факты: повторно / разобрано" : "Facts reused / parsed", ln);
            Q_snprintf(value, vn, "%d / %d", s->stat_facts_reused, s->stat_facts_parsed); break;
    case 4: Q_strlcpy(label, ru ? "Вне окна дат" : "Outside date window", ln);
            Q_snprintf(value, vn, "%d", s->stat_skipped_window); break;
    /* What the size threshold took out of the corpus.  A filter nobody can
     * see is a corpus that quietly shrank. */
    case 18: Q_strlcpy(label, ru ? "Отсеяно по размеру" : "Excluded by size", ln);
             Q_snprintf(value, vn, ru ? "%d (меньше %d КБ)" : "%d (under %d KB)",
                        r->excluded_too_small,
                        cl_game_stats_min_size_kb
                        ? cl_game_stats_min_size_kb->integer : 40);
             break;
    case 5: Q_strlcpy(label, ru ? "Повреждённые файлы" : "Broken files", ln);
            Q_snprintf(value, vn, "%d", r->broken_files); break;
    case 6: Q_strlcpy(label, ru ? "Частично разобраны" : "Partial files", ln);
            Q_snprintf(value, vn, "%d", r->partial_files); break;
    case 7: Q_strlcpy(label, ru ? "Дубликаты: точные / кандидаты" : "Duplicates exact / candidates", ln);
            Q_snprintf(value, vn, "%d / %d", s->stat_duplicates_exact, s->stat_duplicates_maybe); break;
    case 8: Q_strlcpy(label, ru ? "Обходов корней" : "Root walks", ln);
            Q_snprintf(value, vn, "%d", s->stat_root_walks); break;
    case 9: Q_strlcpy(label, ru ? "Доп. обходов из статистики" : "Stats extra directory walks", ln);
            Q_snprintf(value, vn, "%d", s->stat_stats_extra_walks); break;
    case 10: Q_strlcpy(label, ru ? "Доп. обходов из интро" : "Intro extra directory walks", ln);
            Q_snprintf(value, vn, "%d", s->stat_intro_extra_walks); break;
    case 11: Q_strlcpy(label, ru ? "Поколение снимка" : "Snapshot generation", ln);
             Q_snprintf(value, vn, "%u", s->generation); break;
    case 12: Q_strlcpy(label, ru ? "Кэш (байт) / память (байт)" : "Cache bytes / memory bytes", ln);
             Q_snprintf(value, vn, "%lld / %lld", (long long)s->stat_cache_bytes,
                        (long long)s->stat_memory_bytes); break;
    default: Q_strlcpy(label, ru ? "Фоновая работа" : "Worker", ln);
             Q_snprintf(value, vn, "%s %d/%d", pr.active ? (ru ? "идёт" : "running")
                                                         : (ru ? "простой" : "idle"),
                        pr.files_checked, pr.files_discovered);
             break;
    }
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

static void gs_draw_button_ex(int x, int y, int w, const char *label,
                              bool hot, bool enabled, int a, int font)
{
    /* Disabled reads as disabled: a flatter plate, a dimmer label, and no
     * hover highlight, so nothing invites a click that would do nothing. */
    if (!enabled)
        hot = false;

    R_DrawFill32(x, y, w, gs_ctl_h,
                 enabled ? MenuColors_Get(hot ? MENU_COLOR_WINDOW_HOVER : MENU_COLOR_WINDOW_BUTTON, gs_color(hot ? 70 : 45, hot ? 70 : 45,
                                    hot ? 90 : 55, a))
                         : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(30, 31, 38, a)));
    R_DrawFill32(x, y, w, 1,
                 enabled ? MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(110, 110, 130, a))
                         : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(62, 64, 76, a)));
    gs_text(x + gs_font_w / 2, y + (gs_ctl_h - gs_font_h) / 2, w - gs_font_w,
            label,
            enabled ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, gs_color(220, 220, 230, 255))
                    : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(108, 112, 126, 255)), font);
}

static void gs_draw_button(int x, int y, int w, const char *label,
                           bool hot, int a, int font)
{
    gs_draw_button_ex(x, y, w, label, hot, true, a, font);
}

static bool gs_hit(int x, int y, int w, int h)
{
    return gs_mx >= x && gs_mx < x + w && gs_my >= y && gs_my < y + h;
}

void GS_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!gs_visible)
        return;

    gs_layout(hud_width, hud_height);
    gs_requery();

    int a = gs_alpha_u8();
    bool ru = gs_ru();

    /* Panel */
    R_DrawFill32(gs_win_x, gs_win_y, gs_win_w, gs_win_h, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, gs_color(14, 16, 22, a)));
    R_DrawFill32(gs_win_x, gs_win_y, gs_win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 100, 130, a)));
    R_DrawFill32(gs_win_x, gs_win_y + gs_win_h - 1, gs_win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(60, 66, 84, a)));
    R_DrawFill32(gs_win_x, gs_win_y, 1, gs_win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(60, 66, 84, a)));
    R_DrawFill32(gs_win_x + gs_win_w - 1, gs_win_y, 1, gs_win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(60, 66, 84, a)));

    int header_h = gs_row_h + 4;
    R_DrawFill32(gs_win_x + 1, gs_win_y + 1, gs_win_w - 2, header_h - 2,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(28, 32, 44, a)));
    gs_text(gs_win_x + gs_pad, gs_win_y + (header_h - gs_font_h) / 2,
            gs_win_w - gs_pad * 2 - gs_close_w, gs_L_title(),
            MenuColors_Get(MENU_COLOR_WINDOW_TITLE, gs_color(235, 235, 245, 255)), font_pic);

    {
        R_DrawFill32(gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h,
                     MenuColors_Get(gs_hit(gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h) ? MENU_COLOR_WINDOW_HOVER : MENU_COLOR_WINDOW_BUTTON, gs_color(gs_hit(gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h)
                              ? 60 : 40, 46, 62, a)));
        /* A small cog drawn from fills, so it needs no atlas glyph. */
        int cx = gs_gear_x + gs_gear_w / 2;
        int cy = gs_gear_y + gs_gear_h / 2;
        int t2 = max(1, gs_gear_h / 8);
        uint32_t gc = MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(220, 225, 240, 255));
        R_DrawFill32(cx - t2, cy - t2 * 3, t2 * 2, t2 * 6, gc);
        R_DrawFill32(cx - t2 * 3, cy - t2, t2 * 6, t2 * 2, gc);
        R_DrawFill32(cx - t2 * 2, cy - t2 * 2, t2 * 4, t2 * 4, gc);
        R_DrawFill32(cx - t2, cy - t2, t2 * 2, t2 * 2,
                     MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(30, 34, 46, 255)));
    }

    R_DrawFill32(gs_close_x, gs_close_y, gs_close_w, gs_close_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, gs_color(80, 30, 30, a)));
    gs_text(gs_close_x + gs_font_w / 2, gs_close_y + (gs_close_h - gs_font_h) / 2,
            gs_close_w, "X", MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, gs_color(240, 220, 220, 255)), font_pic);

    /* Controls */
    {
        char buf[GS_FIELD_MAX];
        bool alias_focus = gs_field == GS_FIELD_ALIASES;
        bool days_focus  = gs_field == GS_FIELD_DAYS;

        R_DrawFill32(gs_alias_x, gs_alias_y, gs_alias_w, gs_ctl_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, gs_color(alias_focus ? 40 : 26, alias_focus ? 46 : 30,
                              alias_focus ? 64 : 40, a)));
        /* The label is its own column.  Formatting it into the same string as
         * the value meant the value was measured, scrolled and truncated
         * together with a prefix that never changes. */
        const char *alias_label = ru ? "Ники:" : "Aliases:";
        int label_w = (gs_glyph_count(alias_label) + 1) * gs_font_w;
        gs_text(gs_alias_x + 3, gs_alias_y + (gs_ctl_h - gs_font_h) / 2,
                label_w, alias_label, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(170, 180, 205, 255)), font_pic);

        int text_x = gs_alias_x + 3 + label_w;
        int text_w = gs_alias_w - 6 - label_w;
        int text_cols = text_w / gs_font_w;
        gs_alias_text_x    = text_x;
        gs_alias_text_cols = text_cols;

        if (alias_focus) {
            /* Show the window around the caret, so a value longer than the
             * box scrolls instead of disappearing off the right edge. */
            int first = 0, caret_col = 0;
            Q2PX_TextField_Window(&gs_edit, text_cols, &first, &caret_col);
            Q_strlcpy(buf, gs_field_buf + first, sizeof(buf));
            if (text_cols > 0 && (int)strlen(buf) > text_cols)
                buf[text_cols] = 0;
            gs_text(text_x, gs_alias_y + (gs_ctl_h - gs_font_h) / 2,
                    text_w, buf, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(215, 220, 235, 255)), font_pic);
            if ((Sys_Milliseconds() / 400) & 1)
                R_DrawFill32(text_x + caret_col * gs_font_w, gs_alias_y + 3,
                             max(1, gs_font_w / 2), gs_ctl_h - 6,
                             MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(200, 220, 255, 255)));
        } else {
            const char *shown =
                cl_game_stats_names && cl_game_stats_names->string[0]
                ? cl_game_stats_names->string
                : Cvar_VariableString("name");
            gs_text(text_x, gs_alias_y + (gs_ctl_h - gs_font_h) / 2,
                    text_w, shown, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(215, 220, 235, 255)), font_pic);
        }

        /* ASCII only: the overlay draws through the CP1251 interface
         * atlas, and a 3-byte UTF-8 arrow came out as two question
         * marks on screen. */
        gs_draw_button_ex(gs_pick_x, gs_alias_y, gs_pick_w, "...",
                          gs_hit(gs_pick_x, gs_alias_y, gs_pick_w, gs_ctl_h),
                          true, a, font_pic);

        R_DrawFill32(gs_days_x, gs_alias_y, gs_days_w, gs_ctl_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, gs_color(days_focus ? 40 : 26, days_focus ? 46 : 30,
                              days_focus ? 64 : 40, a)));
        if (days_focus) Q_strlcpy(buf, gs_field_buf, sizeof(buf));
        else            Q_snprintf(buf, sizeof(buf), "%dd",
                                   cl_game_stats_days ? cl_game_stats_days->integer : 7);
        gs_text(gs_days_x + 3, gs_alias_y + (gs_ctl_h - gs_font_h) / 2,
                gs_days_w - 6, buf, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(215, 220, 235, 255)), font_pic);
        if (days_focus) {
            int first = 0, caret_col = 0;
            Q2PX_TextField_Window(&gs_edit, (gs_days_w - 6) / gs_font_w,
                                  &first, &caret_col);
            if ((Sys_Milliseconds() / 400) & 1)
                R_DrawFill32(gs_days_x + 3 + caret_col * gs_font_w,
                             gs_alias_y + 3, max(1, gs_font_w / 2),
                             gs_ctl_h - 6, MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(200, 220, 255, 255)));
        }

        /* Only exists when there is something to play: a control that does
         * nothing when you press it is worse than no control. */
        /* Always in its place, greyed out when there is nothing to play:
         * a control that disappears leaves a hole and moves the row around. */
        gs_draw_button_ex(gs_play_x, gs_alias_y, gs_play_w,
                          ru ? "проиграть" : "play demo",
                          gs_hit(gs_play_x, gs_alias_y, gs_play_w, gs_ctl_h),
                          gs_selected_file(NULL) != NULL, a, font_pic);

        gs_draw_button(gs_btn_refresh_x, gs_alias_y, gs_btn_w,
                       ru ? "обновить" : "refresh",
                       gs_hit(gs_btn_refresh_x, gs_alias_y, gs_btn_w, gs_ctl_h),
                       a, font_pic);
        gs_draw_button(gs_btn_rebuild_x, gs_alias_y, gs_btn_w,
                       ru ? "пересчёт" : "rebuild",
                       gs_hit(gs_btn_rebuild_x, gs_alias_y, gs_btn_w, gs_ctl_h),
                       a, font_pic);
        gs_draw_button(gs_btn_clear_x, gs_alias_y, gs_btn_w,
                       gs_confirm_clear ? (ru ? "точно?" : "confirm?")
                                        : (ru ? "очистить" : "clear"),
                       gs_hit(gs_btn_clear_x, gs_alias_y, gs_btn_w, gs_ctl_h),
                       a, font_pic);
    }

    gs_update_tip();

    /* Tabs */
    for (int i = 0; i < GS_TAB_COUNT; i++) {
        bool active = (gs_tab == (gs_tab_t)i);
        R_DrawFill32(gs_tab_x[i], gs_tab_y, gs_tab_w[i], gs_tab_h,
                     MenuColors_Get(active ? MENU_COLOR_WINDOW_SELECTION : MENU_COLOR_WINDOW_BUTTON, gs_color(active ? 55 : 30, active ? 62 : 34,
                              active ? 86 : 44, a)));
        gs_text(gs_tab_x[i] + gs_font_w, gs_tab_y + (gs_tab_h - gs_font_h) / 2,
                gs_tab_w[i] - gs_font_w, gs_L_tab((gs_tab_t)i),
                active ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(255, 255, 255, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(170, 175, 195, 255)),
                font_pic);
    }

    /* Search box, on its own tab only. */
    if (gs_tab == GS_TAB_SEARCH) {
        R_DrawFill32(gs_search_x, gs_search_y, gs_search_w, gs_ctl_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD, gs_color(gs_search_focus ? 40 : 26,
                              gs_search_focus ? 46 : 30,
                              gs_search_focus ? 64 : 40, a)));

        const char *lbl = ru ? "Поиск:" : "Search:";
        int lw = (gs_glyph_count(lbl) + 1) * gs_font_w;
        gs_text(gs_search_x + 3, gs_search_y + (gs_ctl_h - gs_font_h) / 2,
                lw, lbl, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(170, 180, 205, 255)), font_pic);
        int tx = gs_search_x + 3 + lw;
        int tw = gs_search_w - 6 - lw;
        int cols = tw / gs_font_w;
        if (gs_search_buf[0] || gs_search_focus) {
            int first = 0, caret = 0;
            Q2PX_TextField_Window(&gs_search, cols, &first, &caret);
            char shown[GS_FIELD_MAX];
            Q_strlcpy(shown, gs_search_buf + first, sizeof(shown));
            if (cols > 0 && (int)strlen(shown) > cols)
                shown[cols] = 0;
            gs_text(tx, gs_search_y + (gs_ctl_h - gs_font_h) / 2, tw, shown,
                    MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(215, 220, 235, 255)), font_pic);
            if (gs_search_focus && ((Sys_Milliseconds() / 400) & 1))
                R_DrawFill32(tx + caret * gs_font_w, gs_search_y + 3,
                             max(1, gs_font_w / 2), gs_ctl_h - 6,
                             MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, gs_color(200, 220, 255, 255)));
        } else {
            gs_text(tx, gs_search_y + (gs_ctl_h - gs_font_h) / 2, tw,
                    ru ? "карта, ник, мод, режим — часть слова"
                       : "map, player, mod, mode — any part of a word",
                    MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(120, 126, 145, 255)), font_pic);
        }
    }

    /* Rows */
    gs_view_ensure();
    int rows = gs_view_count;
    if (gs_scroll > max(0, rows - gs_visible_rows))
        gs_scroll = max(0, rows - gs_visible_rows);
    if (gs_scroll < 0) gs_scroll = 0;

    bool table = gs_tab_is_table(gs_tab);
    if (table)
        gs_layout_columns();

    /* Column header, with the draggable separators the browser has. */
    if (table && gs_num_cols > 0) {
        R_DrawFill32(gs_list_x, gs_hdr_y, gs_list_w, gs_row_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(34, 38, 52, a)));
        for (int c = 0; c < gs_num_cols; c++) {
            const char *nm = ru ? gs_cols[c].name_ru : gs_cols[c].name_en;
            gs_text(gs_col_x[c] + 3, gs_hdr_y + (gs_row_h - gs_font_h) / 2,
                    gs_col_w(c) - 6, nm, MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(150, 158, 182, 255)), font_pic);
            if (c + 1 < gs_num_cols)
                R_DrawFill32(gs_col_x[c + 1] - 1, gs_hdr_y, 1, gs_row_h,
                             MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(70, 76, 96, a)));
        }
    }

    for (int i = 0; i < gs_visible_rows; i++) {
        int idx = gs_scroll + i;
        if (idx >= rows)
            break;
        const gs_view_row_t *v = &gs_view[idx];
        int ry = gs_list_y + i * gs_row_h;

        if (v->kind == GSV_GROUP) {
            /* A section header, opened and closed with the same [+]/[-] the
             * cvar reference uses. */
            R_DrawFill32(gs_list_x, ry, gs_list_w, gs_row_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(40, 45, 62, a)));
            if (idx == gs_selected)
                R_DrawFill32(gs_list_x, ry, gs_list_w, gs_row_h,
                             MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, gs_color(58, 68, 104, a)));
            char head[128];
            Q_snprintf(head, sizeof(head), "[%s]  %s   (%d)",
                       gs_collapsed[v->mode] ? "+" : "-",
                       DLI_ModeLabel((dli_mode_t)v->mode, ru), v->count);
            gs_text(gs_list_x + 3, ry + (gs_row_h - gs_font_h) / 2,
                    gs_list_w - 6, head, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(225, 230, 245, 255)), font_pic);
            continue;
        }

        if (cl_game_stats_row_colors && cl_game_stats_row_colors->integer &&
            (idx & 1))
            R_DrawFill32(gs_list_x, ry, gs_list_w, gs_row_h, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(22, 24, 32, a)));
        if (idx == gs_selected)
            R_DrawFill32(gs_list_x, ry, gs_list_w, gs_row_h, MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, gs_color(50, 60, 96, a)));

        if (!table) {
            char label[192], value[192];
            label[0] = value[0] = 0;
            if (gs_tab == GS_TAB_SUMMARY)
                gs_summary_row(v->index, label, sizeof(label), value, sizeof(value));
            else
                gs_data_row(v->index, label, sizeof(label), value, sizeof(value));
            int half = gs_list_w / 2;
            gs_text(gs_list_x + 2, ry + (gs_row_h - gs_font_h) / 2, half - 4,
                    label, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(215, 220, 235, 255)), font_pic);
            if (value[0])
                gs_text(gs_list_x + half, ry + (gs_row_h - gs_font_h) / 2,
                        gs_list_w - half - 2, value,
                        MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, gs_color(180, 200, 235, 255)), font_pic);
            continue;
        }

        /* One cell per column, each with its own colour: the eye finds a
         * result or a map far faster when the columns do not all look the
         * same, which is the whole point of the browser's table. */
        char cell[GS_MAX_COLS][96];
        uint32_t col[GS_MAX_COLS];
        for (int c = 0; c < GS_MAX_COLS; c++) { cell[c][0] = 0; col[c] = gs_color(200, 206, 224, 255); }

        switch (gs_tab) {
        case GS_TAB_MATCHES:
        case GS_TAB_SEARCH: {
            const dli_match_row_t *r = &gs_res.rows[v->index];
            struct tm lt;
            time_t tt = (time_t)r->date;
#ifdef _WIN32
            localtime_s(&lt, &tt);
#else
            localtime_r(&tt, &lt);
#endif
            Q_snprintf(cell[0], sizeof(cell[0]), "%04d-%02d-%02d",
                       lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
            Q_snprintf(cell[1], sizeof(cell[1]), "%02d:%02d",
                       lt.tm_hour, lt.tm_min);
            Q_strlcpy(cell[2], r->map, sizeof(cell[2]));
            Q_strlcpy(cell[3], r->mod[0] ? r->mod : "-", sizeof(cell[3]));
            Q_strlcpy(cell[4], DLI_ModeLabel(r->mode, ru), sizeof(cell[4]));
            Q_strlcpy(cell[5], gs_L_result(r->result), sizeof(cell[5]));
            Q_snprintf(cell[6], sizeof(cell[6]), "%d/%d", r->frags, r->deaths);
            gs_size_short(cell[7], sizeof(cell[7]), r->file_size);
            Q_strlcpy(cell[8], DLI_TypeLabel(r->type), sizeof(cell[8]));
            col[0] = gs_color(160, 172, 200, 255);
            col[1] = gs_color(150, 162, 190, 255);
            col[2] = gs_color(150, 210, 170, 255);
            col[3] = gs_color(215, 185, 135, 255);
            col[4] = gs_color(180, 180, 220, 255);
            col[5] = r->result == DLI_RESULT_WIN  ? gs_color(140, 225, 150, 255)
                   : r->result == DLI_RESULT_LOSS ? gs_color(230, 140, 140, 255)
                   : r->result == DLI_RESULT_DRAW ? gs_color(225, 210, 140, 255)
                                                  : gs_color(150, 150, 160, 255);
            col[6] = gs_color(210, 200, 165, 255);
            col[7] = gs_color(185, 190, 210, 255);
            col[8] = gs_color(140, 148, 170, 255);
            break;
        }
        case GS_TAB_OPPONENTS: {
            const dli_named_bucket_t *b = &gs_res.opponents[v->index];
            Q_strlcpy(cell[0], b->key, sizeof(cell[0]));
            Q_snprintf(cell[1], sizeof(cell[1]), "%d", b->b.count);
            Q_snprintf(cell[2], sizeof(cell[2]), "%d/%d/%d",
                       b->b.wins, b->b.losses, b->b.draws);
            gs_date_short(cell[3], sizeof(cell[3]), b->last_date);
            col[0] = gs_color(215, 205, 165, 255);
            col[2] = gs_color(180, 205, 235, 255);
            col[3] = gs_color(160, 172, 200, 255);
            break;
        }
        case GS_TAB_MAPS: {
            const dli_named_bucket_t *b = &gs_res.maps[v->index];
            Q_strlcpy(cell[0], b->key, sizeof(cell[0]));
            Q_snprintf(cell[1], sizeof(cell[1]), "%d", b->b.count);
            Q_snprintf(cell[2], sizeof(cell[2]), "%d/%d/%d",
                       b->b.wins, b->b.losses, b->b.draws);
            Q_snprintf(cell[3], sizeof(cell[3]), "%d/%d", b->b.frags, b->b.deaths);
            gs_date_short(cell[4], sizeof(cell[4]), b->last_date);
            col[0] = gs_color(150, 210, 170, 255);
            col[2] = gs_color(180, 205, 235, 255);
            col[3] = gs_color(210, 200, 165, 255);
            col[4] = gs_color(160, 172, 200, 255);
            break;
        }
        default: {
            const dli_bucket_t *b = &gs_res.modes[v->index];
            Q_strlcpy(cell[0], DLI_ModeLabel((dli_mode_t)v->index, ru), sizeof(cell[0]));
            Q_snprintf(cell[1], sizeof(cell[1]), "%d", b->count);
            Q_snprintf(cell[2], sizeof(cell[2]), "%d/%d/%d",
                       b->wins, b->losses, b->draws);
            Q_snprintf(cell[3], sizeof(cell[3]), "%d/%d", b->frags, b->deaths);
            col[0] = gs_color(180, 180, 220, 255);
            col[2] = gs_color(180, 205, 235, 255);
            col[3] = gs_color(210, 200, 165, 255);
            break;
        }
        }

        for (int c = 0; c < gs_num_cols; c++) {
            if (!cell[c][0])
                continue;
            int cw = gs_col_w(c) - 6;
            int cx = gs_col_x[c] + 3;
            if (gs_cols[c].align) {
                int used = gs_glyph_count(cell[c]) * gs_font_w;
                if (used < cw)
                    cx += cw - used;
            }
            gs_text(cx, ry + (gs_row_h - gs_font_h) / 2, cw, cell[c],
                    col[c], font_pic);
        }
    }

    if (rows == 0) {
        gs_text(gs_list_x + 2, gs_list_y + 2, gs_list_w - 4,
                gs_tab == GS_TAB_SEARCH && gs_search_buf[0]
                  ? (ru ? "Ничего не найдено" : "Nothing found")
                  : (ru ? "Нет данных за выбранный период"
                        : "No data in the selected period"),
                MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(180, 180, 190, 255)), font_pic);
    }

    /* The pane on the right: what the selected row actually is. */
    if (gs_detail_w > 0) {
        int split_h = gs_list_y + gs_list_h - gs_hdr_y;

        R_DrawFill32(gs_detail_x, gs_hdr_y, gs_detail_w, gs_row_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_HEADER, gs_color(34, 38, 52, a)));

        /* A visible, grabbable bar rather than a hairline: it lights up under
         * the pointer so it reads as something you can pull. */
        bool over = gs_detail_drag ||
                    gs_hit(gs_split_x, gs_hdr_y, gs_split_w, split_h);
        R_DrawFill32(gs_split_x, gs_hdr_y, gs_split_w, split_h,
                     over ? MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(96, 120, 170, 255))
                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, gs_color(58, 64, 84, a)));
        /* Three grip ticks in the middle, the usual sign for a handle. */
        int gy = gs_hdr_y + split_h / 2 - gs_row_h / 2;
        for (int i = 0; i < 3; i++)
            R_DrawFill32(gs_split_x + 1, gy + i * 4, max(1, gs_split_w - 2), 1,
                         over ? MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(210, 225, 255, 255))
                              : MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(120, 128, 152, 255)));

        gs_draw_detail(gs_detail_x + 3, gs_hdr_y, gs_detail_w - 6, a, font_pic, ru);
    } else {
        /* A pane that did not draw owns no hit rects.  Leaving the previous
         * tab's rows behind makes a click in empty space play a demo. */
        gs_detail_recent_n = 0;
    }

    gs_draw_picker(a, font_pic, ru);
    gs_draw_tip(a, font_pic);

    /* Bottom line: worker progress while it runs, otherwise the shortcuts.
     * A wait always names what it is waiting for and how far it has got. */
    {
        dli_progress_t pr = DLI_GetProgress();
        char line[200];
        uint32_t col;
        if (pr.active) {
            Q_snprintf(line, sizeof(line),
                       ru ? "Анализ демок %d/%d" : "Analyzing demos %d/%d",
                       pr.files_checked, pr.files_discovered);
            col = MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, gs_color(150, 200, 150, 255));
        } else {
            Q_snprintf(line, sizeof(line),
                       ru ? "F5 обновить  Ctrl+R пересчитать  Ctrl+L ники  "
                            "S сортировка  Tab вкладка  Esc закрыть"
                          : "F5 refresh  Ctrl+R rebuild  Ctrl+L aliases  "
                            "S sort  Tab next tab  Esc close");
            col = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(130, 140, 165, 255));
        }
        gs_text(gs_list_x + 2, gs_win_y + gs_win_h - gs_row_h,
                gs_list_w - 4, line, col, font_pic);
    }

    if (!(cl_game_stats_fullscreen && cl_game_stats_fullscreen->integer)) {
        R_DrawFill32(gs_grip_x, gs_grip_y, gs_grip, gs_grip,
                     MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, gs_color(70, 76, 96, a)));
    }
}


/* ------------------------------------------------------------------ */
/* Discovered-name picker                                              */
/*                                                                     */
/* Suggestions, never adoption.  The list is built from recorder-POV    */
/* identities in local DM2 only, so an opponent, a spectator or an MVD2 */
/* participant can never end up counted as you.                        */
/* ------------------------------------------------------------------ */

static bool gs_alias_has(const char *name)
{
    if (!name || !name[0] || !cl_game_stats_names)
        return false;
    char key[DLI_NAME_SIZE], one[DLI_NAME_SIZE];
    DMF_NormalizeName(key, sizeof(key), name);
    const char *p = cl_game_stats_names->string;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char raw[DLI_NAME_SIZE * 4];
        if (len >= sizeof(raw)) len = sizeof(raw) - 1;
        memcpy(raw, p, len);
        raw[len] = 0;
        DMF_NormalizeName(one, sizeof(one), raw);
        if (one[0] && !strcmp(one, key))
            return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

/* Add or remove ONE name.  Rebuilt from the parsed list rather than by string
 * surgery, so commas, duplicates, stray spaces and colour codes cannot
 * accumulate in the saved value. */
static void gs_alias_toggle(const char *name)
{
    if (!name || !name[0] || !cl_game_stats_names)
        return;
    char key[DLI_NAME_SIZE], one[DLI_NAME_SIZE];
    DMF_NormalizeName(key, sizeof(key), name);
    const bool removing = gs_alias_has(name);

    char out[GS_FIELD_MAX] = "";
    const char *p = cl_game_stats_names->string;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char raw[DLI_NAME_SIZE * 4];
        if (len >= sizeof(raw)) len = sizeof(raw) - 1;
        memcpy(raw, p, len);
        raw[len] = 0;
        while (raw[0] == ' ') memmove(raw, raw + 1, strlen(raw));
        size_t rl = strlen(raw);
        while (rl && raw[rl - 1] == ' ') raw[--rl] = 0;
        DMF_NormalizeName(one, sizeof(one), raw);
        if (one[0] && !(removing && !strcmp(one, key))) {
            if (out[0]) Q_strlcat(out, ",", sizeof(out));
            Q_strlcat(out, raw, sizeof(out));
        }
        if (!comma) break;
        p = comma + 1;
    }
    if (!removing) {
        if (out[0]) Q_strlcat(out, ",", sizeof(out));
        Q_strlcat(out, name, sizeof(out));
    }
    Cvar_Set("cl_game_stats_names", out);
    gs_mark_dirty();
    gs_detail_invalidate();
}

static void gs_pick_refresh(void)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();
    unsigned gen = s ? s->generation : (unsigned)-1;
    if (gs_pick_gen == gen)
        return;
    gs_pick_gen = gen;
    gs_pick_n = DLI_DiscoverPovNames(s, gs_pick, q_countof(gs_pick));
}

static void gs_draw_picker(int a, int font_pic, bool ru)
{
    if (!gs_pick_open)
        return;
    gs_pick_refresh();

    const int rows = max(1, min(gs_pick_n, 12));
    gs_pick_row_h = gs_row_h;
    gs_pick_w0 = max(gs_font_w * 34, gs_alias_w);
    gs_pick_x0 = gs_alias_x;
    gs_pick_y0 = gs_alias_y + gs_ctl_h + 2;
    if (gs_pick_x0 + gs_pick_w0 > gs_win_x + gs_win_w - gs_pad)
        gs_pick_x0 = gs_win_x + gs_win_w - gs_pad - gs_pick_w0;

    const int h = (rows + 1) * gs_pick_row_h + 4;
    R_DrawFill32(gs_pick_x0, gs_pick_y0, gs_pick_w0, h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, gs_color(20, 23, 34, max(a, 235))));
    R_DrawFill32(gs_pick_x0, gs_pick_y0, gs_pick_w0, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(gs_pick_x0, gs_pick_y0 + h - 1, gs_pick_w0, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(gs_pick_x0, gs_pick_y0, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));
    R_DrawFill32(gs_pick_x0 + gs_pick_w0 - 1, gs_pick_y0, 1, h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, gs_color(90, 110, 160, 255)));

    gs_text(gs_pick_x0 + 4, gs_pick_y0 + 2 + (gs_pick_row_h - gs_font_h) / 2,
            gs_pick_w0 - 8,
            ru ? "имена, под которыми записаны твои демки"
               : "names your own recordings were made under",
            MenuColors_Get(MENU_COLOR_WINDOW_MUTED, gs_color(150, 158, 182, 255)), font_pic);

    if (!gs_pick_n) {
        gs_text(gs_pick_x0 + 4,
                gs_pick_y0 + 2 + gs_pick_row_h + (gs_pick_row_h - gs_font_h) / 2,
                gs_pick_w0 - 8,
                ru ? "(пока ни одной локальной демки)" : "(no local recordings yet)",
                MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(190, 198, 218, 255)), font_pic);
        return;
    }

    for (int i = 0; i < rows; i++) {
        int ry = gs_pick_y0 + 2 + (i + 1) * gs_pick_row_h;
        bool over = gs_hit(gs_pick_x0, ry, gs_pick_w0, gs_pick_row_h);
        if (over)
            R_DrawFill32(gs_pick_x0 + 1, ry, gs_pick_w0 - 2, gs_pick_row_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, gs_color(46, 54, 78, 255)));
        char d[32];
        gs_date_short(d, sizeof(d), gs_pick[i].last_date);
        char line[160];
        Q_snprintf(line, sizeof(line), "[%s] %-16s  %s %d  %s",
                   gs_alias_has(gs_pick[i].name) ? "x" : " ",
                   gs_pick[i].name,
                   ru ? "демок" : "demos", gs_pick[i].count, d);
        gs_text(gs_pick_x0 + 4, ry + (gs_pick_row_h - gs_font_h) / 2,
                gs_pick_w0 - 8, line, MenuColors_Get(MENU_COLOR_WINDOW_TEXT, gs_color(210, 218, 238, 255)), font_pic);
    }
}

/* Returns true when the click belonged to the picker. */
static bool gs_picker_click(void)
{
    if (!gs_pick_open)
        return false;
    const int rows = max(1, min(gs_pick_n, 12));
    const int h = (rows + 1) * gs_pick_row_h + 4;
    if (!gs_hit(gs_pick_x0, gs_pick_y0, gs_pick_w0, h)) {
        gs_pick_open = false;   /* a click outside closes it, nothing else */
        return false;
    }
    for (int i = 0; i < rows && i < gs_pick_n; i++) {
        int ry = gs_pick_y0 + 2 + (i + 1) * gs_pick_row_h;
        if (gs_hit(gs_pick_x0, ry, gs_pick_w0, gs_pick_row_h)) {
            gs_alias_toggle(gs_pick[i].name);
            return true;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Actions                                                             */
/* ------------------------------------------------------------------ */

/* Play the demo behind ONE result row, whatever selected it: the table, the
 * Play button, or a recent row inside the detail pane.  One implementation, so
 * "this plays that demo" cannot mean three slightly different things.  Same
 * route the Demo Browser uses: the engine's own `demo` command, with the
 * leading `demos/` dropped because the command accepts either form. */
static void gs_play_row(int row_index)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();
    if (!s || row_index < 0 || row_index >= gs_res.num_rows)
        return;
    const dli_match_row_t *r = &gs_res.rows[row_index];
    if (r->file_index < 0 || r->file_index >= s->num_files)
        return;
    const dli_file_t *f = &s->files[r->file_index];
    const char *path = f->vfs_path && f->vfs_path[0] ? f->vfs_path
                     : (f->rel_path ? f->rel_path : NULL);
    if (!path || !path[0])
        return;
    if (!Q_strncasecmp(path, "demos/", 6))
        path += 6;

    /* `demo <name>` resolves inside the CURRENT game directory, so a demo
     * recorded under another mod simply is not there — which is exactly the
     * "Couldn't open demo" the console reported.  Switch first, the same way
     * the mods menu and the MVD path already do, and say so rather than
     * changing the mod silently. */
    const char *want = f->game_dir && f->game_dir[0] ? f->game_dir : "baseq2";
    const char *have = Cvar_VariableString("game");
    if (!have[0])
        have = "baseq2";

    if (Q_stricmp(want, have)) {
        Com_Printf("Game Statistics: this demo was recorded under \"%s\"; "
                   "switching from \"%s\" to play it.\n", want, have);
        Cbuf_AddText(&cmd_buffer,
                     va("disconnect; wait; game \"%s\"; wait; demo \"%s\"\n",
                        Q_stricmp(want, "baseq2") ? want : "", path));
    } else {
        Cbuf_AddText(&cmd_buffer, va("demo \"%s\"\n", path));
    }
    GS_Close();
}

/* A row index is only meaningful against the sort that produced it.  Ask for
 * the match by identity instead: the (file, epoch) pair never changes. */
static int gs_find_row(int file_index, int epoch_index)
{
    if (file_index < 0 || epoch_index < 0)
        return -1;
    for (int i = 0; i < gs_res.num_rows; i++)
        if (gs_res.rows[i].file_index == file_index &&
            gs_res.rows[i].epoch_index == epoch_index)
            return i;
    return -1;
}

static void gs_play_selected(void)
{
    const dli_match_row_t *r = NULL;
    if (!gs_selected_file(&r) || !r)
        return;
    gs_play_row((int)(r - gs_res.rows));
}

/* Jump the main table to a match the pane is pointing at, so "which one is
 * that" is answered by the list rather than by memory. */
static void gs_reveal_match_row(int row_index)
{
    if (row_index < 0 || row_index >= gs_res.num_rows)
        return;
    /* Switching tabs restores that tab's saved sort, which REORDERS the rows.
     * Remember who we are looking for, not where they were standing. */
    const int want_file  = gs_res.rows[row_index].file_index;
    const int want_epoch = gs_res.rows[row_index].epoch_index;
    if (gs_tab != GS_TAB_MATCHES && gs_tab != GS_TAB_SEARCH)
        gs_set_tab(GS_TAB_MATCHES);
    row_index = gs_find_row(want_file, want_epoch);
    if (row_index < 0)
        return;
    const dli_match_row_t *r = &gs_res.rows[row_index];
    if (r->mode >= 0 && r->mode < DLI_MODE_COUNT && gs_collapsed[r->mode]) {
        gs_collapsed[r->mode] = false;
        gs_view_mark_dirty();
        gs_layout_store();
    }
    gs_view_ensure();
    for (int i = 0; i < gs_view_count; i++) {
        if (gs_view[i].kind == GSV_DATA && gs_view[i].index == row_index) {
            gs_selected = i;
            if (i < gs_scroll)
                gs_scroll = i;
            else if (i >= gs_scroll + gs_visible_rows)
                gs_scroll = i - gs_visible_rows + 1;
            break;
        }
    }
}

static void gs_toggle_group(int mode)
{
    if (mode < 0 || mode >= DLI_MODE_COUNT)
        return;
    gs_layout_load();
    gs_collapsed[mode] = !gs_collapsed[mode];
    gs_view_mark_dirty();
    gs_layout_store();
}

/* Activate whatever the selection is: a section opens or closes, a match
 * plays. */
static void gs_activate_selected(void)
{
    gs_view_ensure();
    if (gs_selected < 0 || gs_selected >= gs_view_count)
        return;
    const gs_view_row_t *v = &gs_view[gs_selected];
    if (v->kind == GSV_GROUP)
        gs_toggle_group(v->mode);
    else
        gs_play_selected();
}

static void gs_commit_field(void)
{
    if (gs_field == GS_FIELD_ALIASES) {
        Cvar_SetEx("cl_game_stats_names", gs_field_buf, FROM_CONSOLE);
    } else if (gs_field == GS_FIELD_DAYS) {
        int v = atoi(gs_field_buf);
        v = Q_clip(v, 0, 3650);
        char tmp[16];
        Q_snprintf(tmp, sizeof(tmp), "%d", v);
        Cvar_SetEx("cl_game_stats_days", tmp, FROM_CONSOLE);
        /* Widening the window can expose demos whose neutral facts were never
         * decoded; narrowing it never parses anything. */
        DLI_RequestRefresh(DLI_REASON_STATS, false);
    }
    gs_field = GS_FIELD_NONE;
    gs_mark_dirty();
}

static void gs_focus_field(gs_field_t which)
{
    gs_field = which;
    if (which == GS_FIELD_ALIASES) {
        /* Prefill with what is actually being tracked.  Showing an empty box
         * because the cvar happens to be empty looks exactly like the field
         * just erased your nickname. */
        const char *cur = cl_game_stats_names ? cl_game_stats_names->string : "";
        if (!cur[0])
            cur = Cvar_VariableString("name");
        Q2PX_TextField_Init(&gs_edit, gs_field_buf, sizeof(gs_field_buf),
                            cur, false);
    } else {
        char tmp[16];
        Q_snprintf(tmp, sizeof(tmp), "%d",
                   cl_game_stats_days ? cl_game_stats_days->integer : 7);
        Q2PX_TextField_Init(&gs_edit, gs_field_buf, sizeof(gs_field_buf),
                            tmp, true);
    }
}

static void gs_save_geometry(void)
{
    if (cl_game_stats_fullscreen && cl_game_stats_fullscreen->integer)
        return;
    Cvar_SetInteger(cl_game_stats_x, gs_win_x, FROM_CODE);
    Cvar_SetInteger(cl_game_stats_y, gs_win_y, FROM_CODE);
    Cvar_SetInteger(cl_game_stats_w, gs_win_w, FROM_CODE);
    Cvar_SetInteger(cl_game_stats_h, gs_win_h, FROM_CODE);
}

/* Sort is per tab, so a table read by result does not silently reorder the
 * one next door.  Navigation state (selection, scroll, search text, focus) is
 * deliberately NOT restored: reopening mid-search is a bug, not a feature. */
static void gs_sort_persist(void)
{
    gs_layout_load();
    if (gs_tab >= GSL_MAX_TABS)
        return;
    gs_lay.sort_col[gs_tab] = (int)gs_sort_key;
    gs_lay.sort_desc[gs_tab] = gs_sort_desc;
    gs_layout_store();
}

static void gs_sort_restore(void)
{
    gs_layout_load();
    if (gs_tab >= GSL_MAX_TABS)
        return;
    int key = gs_lay.sort_col[gs_tab];
    gs_sort_key = (key >= 0 && key < GS_SORT_COUNT) ? (gs_sort_t)key
                                                    : GS_SORT_DATE;
    gs_sort_desc = gs_lay.sort_desc[gs_tab];
    gs_sort_rows();
}

static void gs_set_tab(gs_tab_t t)
{
    gs_tab = t;
    gs_scroll = 0;
    gs_selected = -1;
    gs_search_focus = false;
    gs_sort_restore();
    gs_view_mark_dirty();
    if (cl_game_stats_remember_tab && cl_game_stats_remember_tab->integer)
        Cvar_SetEx("cl_game_stats_last_tab", gs_tab_ids[t], FROM_CODE);
}

void GS_Open(void)
{
    if (gs_visible)
        return;
    gs_visible = true;
    gs_confirm_clear = false;
    gs_field = GS_FIELD_NONE;
    gs_mark_dirty();

    /* Byte-for-byte mirror of db_open()/SB_Show().  While the console is down
     * the client routes every keystroke to it, so the overlay's field looked
     * focused and the text went into the console instead.  The browser's own
     * comment warns that anything more exotic here — UI_ForceMenuOff on top,
     * custom re-ordering — keeps breaking the text-input pipeline, and that is
     * exactly what happened when this overlay tried it. */
    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU))
            UI_OpenMenu(UIMENU_MAIN);
        else
            Con_Close(true);
    }

    /* Ask the input layer to decide again.  IN_GetCurrentGrab already knows
     * this overlay releases the mouse, but nothing was asking it, so during
     * demo playback the pointer stayed captured and there was no cursor —
     * until the console was toggled and re-evaluated it by accident.  Every
     * other overlay does this on open and close. */
    IN_Activate();

    if (cl_game_stats_remember_tab && cl_game_stats_remember_tab->integer &&
        cl_game_stats_last_tab) {
        for (int i = 0; i < GS_TAB_COUNT; i++)
            if (!Q_stricmp(cl_game_stats_last_tab->string, gs_tab_ids[i]))
                gs_tab = (gs_tab_t)i;
    }

    /* Opening the overlay shows whatever the cache already holds and offers a
     * manual refresh.  It must not silently turn automatic startup work on. */
}

void GS_Close(void)
{
    if (!gs_visible)
        return;
    gs_save_geometry();
    gs_visible = false;
    gs_field = GS_FIELD_NONE;
    gs_confirm_clear = false;
    IN_Activate();
}

bool GS_IsActive(void)
{
    return gs_visible;
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

void GS_MouseEvent(int x, int y)
{
    gs_mouse_px = x;
    gs_mouse_py = y;

    int cx = x, cy = y;
    if (cl_game_stats_pillarbox_workspace &&
        cl_game_stats_pillarbox_workspace->integer)
        SCR_WindowToContent(x, y, &cx, &cy);

    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    if (cw > 0 && ch > 0 && gs_hud_w > 0 && gs_hud_h > 0) {
        gs_mx = cx * gs_hud_w / cw;
        gs_my = cy * gs_hud_h / ch;
    } else {
        gs_mx = cx;
        gs_my = cy;
    }

    if (gs_col_drag >= 0 && gs_col_drag + 1 < gs_num_cols) {
        /* Move width between this column and its right neighbour so the table
         * keeps its total width, exactly like the browser's splitters. */
        int left = gs_col_x[gs_col_drag];
        int right = gs_col_x[gs_col_drag + 2];
        int at = Q_clip(gs_mx, left + gs_font_w * 3, right - gs_font_w * 3);
        float total = 0.0f;
        for (int i = 0; i < gs_num_cols; i++)
            total += gs_cols[i].frac;
        float pair = gs_cols[gs_col_drag].frac + gs_cols[gs_col_drag + 1].frac;
        float span = (float)(right - left);
        if (span > 1.0f && gs_list_w > 0) {
            float share = (float)(at - left) / span;
            gs_cols[gs_col_drag].frac     = pair * share;
            gs_cols[gs_col_drag + 1].frac = pair * (1.0f - share);
            /* Store the WHOLE set, normalized: two numbers out of nine is not
             * a layout, and saving only the pair that moved is what makes a
             * restored table drift a little further every session. */
            if (gs_tab < GSL_MAX_TABS) {
                gs_lay.num_col[gs_tab] = gs_num_cols;
                for (int i = 0; i < gs_num_cols; i++)
                    gs_lay.col[gs_tab][i] = gs_cols[i].frac;
                GSL_Sanitize(&gs_lay);
            }
        }
        (void)total;
        return;
    }
    if (gs_detail_drag) {
        int content_w = gs_win_w - gs_pad * 2;
        int content_right = gs_win_x + gs_pad + content_w;
        int w = Q_clip(content_right - gs_mx, gs_font_w * 10,
                       content_w * 2 / 3);
        /* Never leave the table too narrow to be a table. */
        if (content_w - w < gs_font_w * 20)
            w = content_w - gs_font_w * 20;
        gs_detail_w = w;
        if (gs_tab < GSL_MAX_TABS && content_w > 0)
            gs_lay.detail_frac[gs_tab] =
                Q_clipf((float)w / (float)content_w,
                        GSL_DETAIL_MIN, GSL_DETAIL_MAX);
        return;
    }

    if (gs_dragging) {
        gs_win_x = gs_drag_wx + (gs_mx - gs_drag_mx);
        gs_win_y = gs_drag_wy + (gs_my - gs_drag_my);
        Cvar_SetInteger(cl_game_stats_x, gs_win_x, FROM_CODE);
        Cvar_SetInteger(cl_game_stats_y, gs_win_y, FROM_CODE);
    } else if (gs_resizing) {
        int w = gs_resize_w + (gs_mx - gs_resize_mx);
        int h = gs_resize_h + (gs_my - gs_resize_my);
        Cvar_SetInteger(cl_game_stats_w, max(GS_MIN_W, w), FROM_CODE);
        Cvar_SetInteger(cl_game_stats_h, max(GS_MIN_H, h), FROM_CODE);
    }
}

bool GS_KeyEvent(int key, bool down)
{
    if (!gs_visible)
        return false;
    if (!down) {
        if (key == K_MOUSE1) {
            gs_dragging = gs_resizing = false;
            gs_col_drag = -1;
            gs_detail_drag = false;
            /* One write at the end of a gesture, not one per mouse motion. */
            gs_layout_store();
            gs_save_geometry();
        }
        return true;
    }

    /* Field editing swallows navigation first: Esc cancels the edit, not the
     * overlay, exactly like the accepted browser search box. */
    /* The search box owns the keyboard while it has focus, for the same
     * reason the alias box does: otherwise the arrows walk the tab strip. */
    if (gs_search_focus && gs_tab == GS_TAB_SEARCH) {
        switch (key) {
        case K_ESCAPE:  gs_search_focus = false; return true;
        case K_ENTER:
        case K_KP_ENTER: gs_search_focus = false; gs_view_mark_dirty(); return true;
        default: break;
        }
        if (Q2PX_TextField_Key(&gs_search, key,
                               vid ? vid->get_clipboard_data : NULL)) {
            gs_view_mark_dirty();
            gs_selected = -1;
            gs_scroll = 0;
            gs_mark_dirty();
            return true;
        }
    }

    if (gs_field != GS_FIELD_NONE) {
        switch (key) {
        case K_ESCAPE:      gs_field = GS_FIELD_NONE; return true;
        case K_ENTER:
        case K_KP_ENTER:    gs_commit_field();        return true;
        default: break;
        }
        /* Everything else the editor understands belongs to the editor, and
         * it MUST be asked before this function's own navigation: otherwise
         * LEFT and RIGHT walk the tab strip while the caret sits in a field
         * the user is typing into. */
        if (Q2PX_TextField_Key(&gs_edit, key,
                               vid ? vid->get_clipboard_data : NULL)) {
            gs_mark_dirty();
            return true;
        }
    }

    switch (key) {
    case K_ESCAPE:
        GS_Close();
        return true;
    case K_TAB:
        gs_set_tab((gs_tab_t)((gs_tab + 1) % GS_TAB_COUNT));
        return true;
    case K_ENTER:
    case K_KP_ENTER:
        gs_activate_selected();
        return true;
    case K_SPACE: {
        /* Space opens and closes a section without playing anything. */
        gs_view_ensure();
        if (gs_selected >= 0 && gs_selected < gs_view_count &&
            gs_view[gs_selected].kind == GSV_GROUP)
            gs_toggle_group(gs_view[gs_selected].mode);
        return true;
    }
    case K_RIGHTARROW:
        gs_set_tab((gs_tab_t)((gs_tab + 1) % GS_TAB_COUNT));
        return true;
    case K_LEFTARROW:
        gs_set_tab((gs_tab_t)((gs_tab + GS_TAB_COUNT - 1) % GS_TAB_COUNT));
        return true;
    case K_UPARROW:
        if (gs_selected > 0) gs_selected--;
        if (gs_selected >= 0 && gs_selected < gs_scroll) gs_scroll = gs_selected;
        return true;
    case K_DOWNARROW:
        if (gs_selected + 1 < gs_row_count()) gs_selected++;
        if (gs_selected >= gs_scroll + gs_visible_rows)
            gs_scroll = gs_selected - gs_visible_rows + 1;
        return true;
    case K_PGUP:   gs_scroll = max(0, gs_scroll - gs_visible_rows); return true;
    case K_PGDN:   gs_scroll += gs_visible_rows;                    return true;
    case K_HOME:   gs_scroll = 0; gs_selected = 0;                  return true;
    case K_END:    gs_scroll = max(0, gs_row_count() - gs_visible_rows); return true;
    case K_MWHEELUP:
        if (gs_detail_w > 0 &&
            gs_hit(gs_detail_x, gs_hdr_y, gs_detail_w,
                   gs_list_y + gs_list_h - gs_hdr_y))
            gs_detail_scroll = max(0, gs_detail_scroll - 3);
        else
            gs_scroll = max(0, gs_scroll - 3);
        return true;
    case K_MWHEELDOWN:
        if (gs_detail_w > 0 &&
            gs_hit(gs_detail_x, gs_hdr_y, gs_detail_w,
                   gs_list_y + gs_list_h - gs_hdr_y))
            gs_detail_scroll = min(max(0, gs_detail_lines - gs_detail_visible),
                                   gs_detail_scroll + 3);
        else
            gs_scroll += 3;
        return true;
    case K_F5:
        DLI_RequestRefresh(DLI_REASON_USER, false);
        return true;
    case 'r':
    case 'R':
        if (Key_IsDown(K_CTRL)) {
            DLI_RequestRefresh(DLI_REASON_USER | DLI_REASON_REBUILD_FACTS, true);
            return true;
        }
        break;
    case 'l':
    case 'L':
        if (Key_IsDown(K_CTRL)) {
            gs_focus_field(GS_FIELD_ALIASES);
            return true;
        }
        break;
    case 's':
    case 'S':
        /* Matches are date-ordered by default; this cycles the sort key and
         * a second press on the same key reverses it. */
        if (gs_tab == GS_TAB_MATCHES) {
            if (gs_sort_key == GS_SORT_COUNT - 1 && !gs_sort_desc)
                gs_sort_key = GS_SORT_DATE;
            else if (gs_sort_desc)
                gs_sort_desc = false;
            else {
                gs_sort_key = (gs_sort_key + 1) % GS_SORT_COUNT;
                gs_sort_desc = true;
            }
            gs_sort_rows();
            gs_sort_persist();
            return true;
        }
        break;
    case K_MOUSE1:
        if (gs_hit(gs_close_x, gs_close_y, gs_close_w, gs_close_h)) {
            GS_Close();
            return true;
        }
        if (gs_hit(gs_gear_x, gs_gear_y, gs_gear_w, gs_gear_h)) {
            GS_Close();
            Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_game_statistics\n");
            return true;
        }
        for (int i = 0; i < GS_TAB_COUNT; i++)
            if (gs_hit(gs_tab_x[i], gs_tab_y, gs_tab_w[i], gs_tab_h)) {
                gs_set_tab((gs_tab_t)i);
                return true;
            }
        /* Search box focus, and the Play button while a demo row is up. */
        if (gs_tab == GS_TAB_SEARCH &&
            gs_hit(gs_search_x, gs_search_y, gs_search_w, gs_ctl_h)) {
            gs_search_focus = true;
            gs_field = GS_FIELD_NONE;
            Q2PX_TextField_Init(&gs_search, gs_search_buf,
                                sizeof(gs_search_buf), gs_search_buf, false);
            return true;
        }
        if (gs_hit(gs_play_x, gs_alias_y, gs_play_w, gs_ctl_h)) {
            /* Swallowed either way: a disabled control is not a hole through
             * to whatever is behind it. */
            if (gs_selected_file(NULL))
                gs_play_selected();
            return true;
        }

        /* Column separators and the detail splitter. */
        if (gs_tab_is_table(gs_tab) && gs_my >= gs_hdr_y &&
            gs_my < gs_hdr_y + gs_row_h) {
            int grab = max(3, gs_font_w / 2);
            for (int c = 0; c + 1 < gs_num_cols; c++)
                if (abs(gs_mx - gs_col_x[c + 1]) <= grab) {
                    gs_col_drag = c;
                    return true;
                }
        }
        /* The same rectangle the bar is drawn in, with a little slack so it
         * can be grabbed without pixel-hunting. */
        if (gs_detail_w > 0 &&
            gs_hit(gs_split_x - 2, gs_hdr_y, gs_split_w + 4,
                   gs_list_y + gs_list_h - gs_hdr_y)) {
            gs_detail_drag = true;
            return true;
        }

        if (cl_duel_summary->integer && gs_detail_valid && gs_detail.kind==DLI_DETAIL_MATCH) {
            for (int k=0;k<2;k++) {
                if (!gs_hit(gs_detail_recent_x,duel_jump[k].y,gs_detail_recent_w,gs_detail_recent_h)) continue;
                int row=gs_find_row(gs_detail.match.file_index,gs_detail.match.epoch_index);
                if (row>=0) {
                    int sec=max(0,duel_jump[k].ms/1000-2);
                    gs_play_row(row);
                    if (!gs_visible && sec)
                        Cbuf_AddText(&cmd_buffer,va("wait; wait; seek %d\n",sec));
                }
                return true;
            }
        }
        /* A recent row in the pane is a real match, so it opens like one:
         * one click jumps to it in the Matches tab, a double click plays it. */
        for (int i = 0; i < gs_detail_recent_n; i++) {
            if (!gs_hit(gs_detail_recent_x, gs_detail_recent_y[i],
                        gs_detail_recent_w, gs_detail_recent_h))
                continue;
            int row = gs_find_row(gs_detail.recent[i].file_index,
                                  gs_detail.recent[i].epoch_index);
            if (row < 0)
                return true;        /* outside the listed window; nothing to open */
            unsigned now = Sys_Milliseconds();
            bool again = gs_last_click_row == GS_RECENT_CLICK_BASE + i &&
                         now - gs_last_click_ms <= GS_DOUBLE_CLICK_MS;
            gs_last_click_ms = now;
            gs_last_click_row = GS_RECENT_CLICK_BASE + i;
            if (again)
                gs_play_row(row);
            else
                gs_reveal_match_row(row);
            return true;
        }

        if (gs_picker_click())
            return true;
        if (gs_hit(gs_pick_x, gs_alias_y, gs_pick_w, gs_ctl_h)) {
            gs_pick_open = !gs_pick_open;
            gs_pick_gen = (unsigned)-1;     /* rebuilt from the live snapshot */
            return true;
        }
        if (gs_hit(gs_alias_x, gs_alias_y, gs_alias_w, gs_ctl_h)) {
            gs_focus_field(GS_FIELD_ALIASES);
            /* Then put the caret where the pointer is, as the browser search
             * box does.  Without it the middle of a long value is only
             * reachable by walking there with the arrow keys. */
            if (gs_font_w > 0 && gs_alias_text_cols > 0)
                Q2PX_TextField_CaretAtColumn(
                    &gs_edit, (gs_mx - gs_alias_text_x) / gs_font_w);
            return true;
        }
        if (gs_hit(gs_days_x, gs_alias_y, gs_days_w, gs_ctl_h)) {
            gs_focus_field(GS_FIELD_DAYS);
            return true;
        }
        if (gs_hit(gs_btn_refresh_x, gs_alias_y, gs_btn_w, gs_ctl_h)) {
            DLI_RequestRefresh(DLI_REASON_USER, false);
            return true;
        }
        if (gs_hit(gs_btn_rebuild_x, gs_alias_y, gs_btn_w, gs_ctl_h)) {
            DLI_RequestRefresh(DLI_REASON_USER | DLI_REASON_REBUILD_FACTS, true);
            return true;
        }
        if (gs_hit(gs_btn_clear_x, gs_alias_y, gs_btn_w, gs_ctl_h)) {
            /* Destructive action: two clicks, never one. */
            if (gs_confirm_clear) {
                DLI_ClearMatchFacts();
                gs_confirm_clear = false;
                gs_mark_dirty();
            } else {
                gs_confirm_clear = true;
            }
            return true;
        }
        gs_confirm_clear = false;
        if (gs_hit(gs_grip_x, gs_grip_y, gs_grip, gs_grip)) {
            gs_resizing   = true;
            gs_resize_mx  = gs_mx;
            gs_resize_my  = gs_my;
            gs_resize_w   = gs_win_w;
            gs_resize_h   = gs_win_h;
            return true;
        }
        if (gs_hit(gs_win_x, gs_win_y, gs_win_w, gs_row_h + 4)) {
            gs_dragging  = true;
            gs_drag_mx   = gs_mx;
            gs_drag_my   = gs_my;
            gs_drag_wx   = gs_win_x;
            gs_drag_wy   = gs_win_y;
            return true;
        }
        if (gs_hit(gs_list_x, gs_list_y, gs_list_w, gs_list_h)) {
            int row = (gs_my - gs_list_y) / gs_row_h + gs_scroll;
            if (row >= 0 && row < gs_row_count()) {
                unsigned now = Sys_Milliseconds();
                bool again = (row == gs_last_click_row) &&
                             (now - gs_last_click_ms) <= 400;
                gs_selected = row;
                gs_last_click_row = row;
                gs_last_click_ms = now;
                /* A click on the [+]/[-] opens the section straight away; a
                 * double click anywhere on a row does what Enter does. */
                gs_view_ensure();
                const gs_view_row_t *v = &gs_view[row];
                if (v->kind == GSV_GROUP &&
                    gs_mx <= gs_list_x + gs_font_w * 4)
                    gs_toggle_group(v->mode);
                else if (again)
                    gs_activate_selected();
            }
            return true;
        }
        return true;
    default:
        break;
    }
    return true;
}

bool GS_CharEvent(int ch)
{
    if (!gs_visible || gs_field == GS_FIELD_NONE)
        return false;
    /* This path only runs in the states where the client synthesises
     * characters at all.  In KEY_GAME it never does, which is why the editor
     * is also driven directly from GS_KeyEvent. */
    Q2PX_TextField_Char(&gs_edit, ch);
    gs_mark_dirty();
    return true;
}

int GS_DebugTab(void)
{
    return (int)gs_tab;
}

void GS_DebugFocusAliases(void)
{
    gs_focus_field(GS_FIELD_ALIASES);
}

const char *GS_DebugFieldText(void)
{
    return gs_field_buf;
}

int GS_DebugCtlRect(const char *name, int *x, int *y, int *w, int *h)
{
    int rx, ry, rw, rh;
    if (!name)
        return 0;
    if (!Q_stricmp(name, "days")) {
        rx = gs_days_x; ry = gs_alias_y; rw = gs_days_w; rh = gs_ctl_h;
    } else if (!Q_stricmp(name, "play")) {
        rx = gs_play_x; ry = gs_alias_y; rw = gs_play_w; rh = gs_ctl_h;
    } else if (!Q_stricmp(name, "aliases")) {
        rx = gs_alias_x; ry = gs_alias_y; rw = gs_alias_w; rh = gs_ctl_h;
    } else if (!Q_stricmp(name, "detail")) {
        rx = gs_detail_x; ry = gs_hdr_y; rw = gs_detail_w;
        rh = gs_list_y + gs_list_h - gs_hdr_y;
    } else if (!Q_stricmp(name, "search")) {
        rx = gs_search_x; ry = gs_search_y; rw = gs_search_w; rh = gs_ctl_h;
    } else {
        return 0;
    }
    if (rw <= 0 || rh <= 0)
        return 0;
    if (x) *x = rx;
    if (y) *y = ry;
    if (w) *w = rw;
    if (h) *h = rh;
    return 1;
}

const char *GS_DebugTipAt(int hud_w, int hud_h, int mx, int my)
{
    if (!gs_visible)
        return "";
    gs_layout(hud_w, hud_h);
    gs_mx = mx;
    gs_my = my;
    gs_update_tip();
    return gs_tip;
}

int GS_DebugTabRect(int tab, int *x, int *y, int *w, int *h)
{
    if (tab < 0 || tab >= GS_TAB_COUNT)
        return 0;
    if (x) *x = gs_tab_x[tab];
    if (y) *y = gs_tab_y;
    if (w) *w = gs_tab_w[tab];
    if (h) *h = gs_tab_h;
    return 1;
}

void GS_DebugResetLayout(void)
{
    GSL_Defaults(&gs_lay);
    gs_lay_loaded = true;
    gs_lay_migrate_detail_w = false;
    gs_view_mark_dirty();
}

void GS_DebugRequery(void)
{
    gs_mark_dirty();
    gs_requery();
    gs_view_mark_dirty();
}

int GS_DebugViewCount(void)
{
    gs_view_ensure();
    return gs_view_count;
}

int GS_DebugViewKind(int row)
{
    gs_view_ensure();
    if (row < 0 || row >= gs_view_count)
        return -1;
    return gs_view[row].kind == GSV_GROUP ? 0 : 1;
}

int GS_DebugViewMode(int row)
{
    gs_view_ensure();
    if (row < 0 || row >= gs_view_count)
        return -1;
    return gs_view[row].mode;
}

int GS_DebugViewGroupCount(int row)
{
    gs_view_ensure();
    if (row < 0 || row >= gs_view_count)
        return -1;
    return gs_view[row].count;
}

void GS_DebugSetTab(int tab)
{
    if (tab >= 0 && tab < GS_TAB_COUNT)
        gs_set_tab((gs_tab_t)tab);
}

void GS_DebugSetSearch(const char *text)
{
    Q2PX_TextField_Init(&gs_search, gs_search_buf, sizeof(gs_search_buf),
                        text ? text : "", false);
    gs_view_mark_dirty();
}

void GS_DebugToggleGroup(int mode)
{
    gs_toggle_group(mode);
}

void GS_DebugSelect(int row)
{
    gs_selected = row;
}

bool GS_DebugSelectedIsPlayable(void)
{
    return gs_selected_file(NULL) != NULL;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void GS_Open_f(void)   { GS_Open(); }
static void GS_Close_f(void)  { GS_Close(); }
static void GS_Toggle_f(void) { if (gs_visible) GS_Close(); else GS_Open(); }

static const cmdreg_t gs_cmds[] = {
    { "game_stats_open",   GS_Open_f   },
    { "game_stats_close",  GS_Close_f  },
    { "game_stats_toggle", GS_Toggle_f },
    { "game_stats_layout_reset", gs_layout_reset_f },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void GS_Init(void)
{
    cl_duel_summary = Cvar_Get("cl_duel_summary", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_alpha = Cvar_Get("cl_game_stats_alpha", "0.85",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_scale = Cvar_Get("cl_game_stats_scale", "1.5",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_x = Cvar_Get("cl_game_stats_x", "-2147483648",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_y = Cvar_Get("cl_game_stats_y", "-2147483648",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_w = Cvar_Get("cl_game_stats_w", "0",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_h = Cvar_Get("cl_game_stats_h", "0",
                               CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_show_details = Cvar_Get("cl_game_stats_show_details", "1",
                                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Legacy pixel width of the detail pane.  Superseded by the normalized
     * layout state below; kept only long enough to migrate an existing value
     * once, after which it is retired to 0 and never read again. */
    cl_game_stats_detail_w = Cvar_Get("cl_game_stats_detail_w", "0",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* The single versioned owner of everything the user arranged by hand. */
    cl_game_stats_layout = Cvar_Get("cl_game_stats_layout", "",
                                    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_row_colors = Cvar_Get("cl_game_stats_row_colors", "1",
                                        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_pillarbox_workspace =
        Cvar_Get("cl_game_stats_pillarbox_workspace", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_fullscreen = Cvar_Get("cl_game_stats_fullscreen", "0",
                                        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_remember_tab = Cvar_Get("cl_game_stats_remember_tab", "1",
                                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_last_tab = Cvar_Get("cl_game_stats_last_tab", "summary",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_Register(gs_cmds);
}

void GS_Shutdown(void)
{
    Cmd_Deregister(gs_cmds);
    gs_visible = false;
}
