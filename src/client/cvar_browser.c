/*
 * Q2PRO-X In-Game Cvar Reference Overlay.
 *
 * Two-pane layout: left = search field + filtered+sorted cvar list,
 * right = detail panel. Keyboard + mouse navigation. Live prefix-first
 * filter with contains-fallback. Tab hot-substitutes the best match.
 *
 * Q2PRO-X 2026-04-26: tabs + favorites layered on top of the v1
 * machinery without rewriting it.  Tab strip lives between the search
 * row and the body panes; cb_rebuild_sorted applies tab gate first,
 * then search gate, then prefix-first sort.  Favorites persist in
 * baseq2/q2pro-x/cvar_browser_state.txt (sidecar, not config) via
 * the CBS_* API.
 *
 * Still intentionally NOT implemented (scope-limited / non-goals):
 *   - scrollbar grab (mouse wheel + keyboard only)
 *   - value editing (read-only)
 *   - cvar multi-select / checkboxes
 *   - tree views / advanced query syntax
 *
 * Registry source of truth: the two companion tables declared in
 * `q2prox_cvar_info.h` (q2prox_cvar_info_q2pro[], q2prox_cvar_info_q2prox[]).
 * Current values are read live via Cvar_FindVar(name).
 */

#include "menu_colors.h"
#include "client.h"
#include "ui/ui.h"
#include "cvar_browser.h"
#include "cvar_browser_registry.h"
#include "cvar_browser_search.h"
static cb_query_t cb_query;
#include "cvar_browser_state.h"
#include "q2prox_cvar_info.h"
#include "client/ru_input.h"
#include "common/q2prox_cmd_catalog.h"
#include "scr_oled.h"
#include "interface_font.h"

typedef struct {
    const char *question, *answer;
    const char *const *paragraphs, *const *keywords;
} cb_faq_text_t;

typedef enum { FAQ_CVAR, FAQ_COMMAND, FAQ_QUICK, FAQ_MENU, FAQ_LINK_TYPES } cb_faq_link_t;

typedef struct {
    const char *id;
    int category;
    cb_faq_text_t text[2];
    const char *const *links[FAQ_LINK_TYPES];
} cb_faq_t;
#include "q2prox_faq_data.h"
static bool cb_faq_collapsed[q_countof(cb_faq_categories)];

/* ----- constants ----- */

/* Browser-local font metrics.
 *
 * Q2PRO-X 2026-04-29: rebased on the same 8x8 cell + 5/8-of-cell
 * advance model demo_browser uses, so `cl_cvar_browser_scale N` and
 * `cl_demo_browser_scale N` produce materially the same perceived
 * text size at any N.  Iskra source glyphs sit centred inside an 8x8
 * cell with ~30% padding on each side; rendering at the full cell
 * width and stepping by the full cell width leaves a visible gap
 * between letters.  `cb_advance_w` shrinks only the X step so
 * adjacent glyphs share their padding columns; the texture render
 * width still uses `cb_font_w` so letters aren't horizontally
 * squished.  Capacity / mouse-to-glyph math derives from
 * `cb_advance_w` so the fit numbers reflect the actual on-screen
 * step.  Button widths and centering math keep using `cb_font_w`,
 * which matches demo_browser's pattern (buttons sized for the
 * visible glyph extent, with stepping inside that extent). */
#define CB_BASE_FONT_W       8
#define CB_BASE_FONT_H       8
#define CB_BASE_ROW_PAD      2
#define CB_BASE_HEADER_PAD   6
#define CB_BASE_SEARCH_PAD   6
#define CB_BASE_PAD          6
#define CB_BASE_INNER_PAD    4
#define CB_BASE_GRIP_SIZE    12
/* 2026-04-26: list scrollbar lane width (server-browser parity). */
#define CB_SCROLLBAR_W       10
#define CB_BASE_MIN_W        480
#define CB_BASE_MIN_H        260

#define CB_MAX_SEARCH        64
#define CB_POS_DEFAULT       INT_MIN

static int cb_font_w        = CB_BASE_FONT_W;
static int cb_font_h        = CB_BASE_FONT_H;
static int cb_advance_w     = CB_BASE_FONT_W;     /* per-glyph X step (set in cb_update_metrics) */
static int cb_row_h         = CB_BASE_FONT_H + CB_BASE_ROW_PAD;
static int cb_header_h      = CB_BASE_FONT_H + CB_BASE_HEADER_PAD;
static int cb_search_h      = CB_BASE_FONT_H + CB_BASE_SEARCH_PAD;
static int cb_pad           = CB_BASE_PAD;
static int cb_inner_pad     = CB_BASE_INNER_PAD;
static int cb_grip_size     = CB_BASE_GRIP_SIZE;
static int cb_min_w         = CB_BASE_MIN_W;
static int cb_min_h         = CB_BASE_MIN_H;

#define CB_FONT_W        cb_font_w
#define CB_FONT_H        cb_font_h
#define CB_ADVANCE_W     cb_advance_w
#define CB_ROW_H         cb_row_h
#define CB_HEADER_H      cb_header_h
#define CB_SEARCH_H      cb_search_h
#define CB_PAD           cb_pad
#define CB_GRIP_SIZE     cb_grip_size
#define CB_MIN_W         cb_min_w
#define CB_MIN_H         cb_min_h

/* ----- runtime state ----- */

static bool     cb_visible;
static cb_menu_pick_t cb_menu_pick;
static float    cb_ui_alpha = 1.0f;   /* OLED UI-protection breathe */

static cvar_t  *cb_alpha_cvar;        /* user-configurable window background alpha */
static cvar_t  *cb_lang_cvar;         /* 0=En (default), 1=Ru */
static cvar_t  *cb_scale_cvar;        /* browser-local text/chrome scale */

/* Unified browser-local font atlas (ASCII + Cyrillic), loaded lazily on
 * first draw from baseq2/pics/q2prox_cvar_font.png. The atlas itself keeps
 * the standard 16x16 conchars grid, while the browser chooses its on-screen
 * output size through CB_FONT_W / CB_FONT_H. ASCII (0x20..0x7E) occupies its
 * natural positions; Cyrillic is placed at CP1251 byte positions
 * (0xA8/0xB8 for Ё/ё, 0xC0..0xFF for А..я). If registration fails (zero
 * handle), the draw path falls back to UTF8_TranslitBuffer + standard
 * conchars so the browser still shows readable Latin transliteration rather
 * than garbage. */
static qhandle_t cb_font_pic;
static bool      cb_font_tried;

/* Resize state — same shape as serverbrowser.c. Browser keeps the
 * default centred layout until the user drags the bottom-right grip;
 * after that `cb_user_w` / `cb_user_h` are non-sentinel and the layout
 * code prefers them. Raw-pixel start positions are recorded so
 * `CB_MouseEvent` can compute a live HUD-space delta on every
 * WM_MOUSEMOVE without caring about whether the HUD scale changes
 * mid-drag. */
static int      cb_user_w = CB_POS_DEFAULT;
static int      cb_user_h = CB_POS_DEFAULT;
static bool     cb_resizing;
static int      cb_resize_start_mx, cb_resize_start_my;
static int      cb_resize_start_w,  cb_resize_start_h;

/* Splitter between list and detail pane.  `cb_list_w_override` is
 * the user-chosen width of the left list in HUD pixels.  When < 0,
 * default 55% layout is used. */
static int      cb_list_w_override = -1;
static bool     cb_listpane_resizing;
static int      cb_listpane_resize_start_mx;
static int      cb_listpane_resize_start_w;

/* Inner-list splitter: cvar list pane is itself split into NAME |
 * VALUE columns.  `cb_list_value_w_override` is the user-chosen
 * width of the value column; < 0 = auto (~35 % of the list pane). */
static int      cb_list_name_w, cb_list_value_x, cb_list_value_w;
static int      cb_list_value_w_override = -1;
static bool     cb_listval_resizing;
static int      cb_listval_resize_start_mx;
static int      cb_listval_resize_start_w;

/* Fullscreen toggle — like demo_browser. */
static cvar_t  *cl_cvar_browser_fullscreen;
static int      cb_fs_x, cb_fs_y, cb_fs_w, cb_fs_h;
static bool     cb_fullscreen_on(void);

/* Documented + live registry cache. This is an initial allocation floor,
 * never a limit: every dependent row array grows with the merged providers. */
#define CB_ENTRIES_MAX 4096
static const q2prox_cvar_info_t **cb_entries;
static int cb_entries_capacity, cb_rows_capacity;
static unsigned cb_registry_cvars, cb_registry_commands;
static int                       cb_entries_count;
static bool                      cb_entries_built;

/* Flat All mixes cvar indices with negative tagged command indices.
 * Grouped views use the separate typed row table. Resolve through helpers. */
static int *cb_sorted;
static int      cb_num_sorted;

/* Search field. */
static char     cb_search_buf[CB_MAX_SEARCH];
static int      cb_search_len;

/* Selection / scroll. */
static int      cb_selected = -1;     /* index into cb_sorted */
static int      cb_prev_selected = -2;/* last-drawn selection — detail scroll resets on change */
static int      cb_scroll;            /* index of top visible row in left list */
static int      cb_visible_rows;

/* Detail pane scroll state. `cb_detail_scroll_px` is the pixel offset from
 * the top of the detail content; the draw path clamps it to
 * [0, max(0, content_h - pane_h)] based on the measure pass before
 * rendering. Reset to 0 whenever the selected cvar changes. */
static int      cb_detail_scroll_px;
static int      cb_detail_content_h;
static int      cb_detail_pane_h;

/* 2026-04-26: scrollbar drag state.  Cached track geometry (saved
 * during draw) so the K_MOUSE1 handler can do a "scroll-to-position"
 * jump and the motion handler can keep the thumb under the cursor. */
static bool     cb_list_scroll_dragging;
static int      cb_list_scroll_track_y, cb_list_scroll_track_h;
static bool     cb_detail_scroll_dragging;
static int      cb_detail_scroll_track_y, cb_detail_scroll_track_h;

/* Measure-only pass flag. When set, cb_draw_string is a no-op that still
 * returns the advanced x; the wrapping helpers walk through the text
 * (producing the same y advance per row) without actually calling the
 * renderer. Two passes over the detail block: first measure to learn
 * total content height, then draw with scroll + clip applied. */
static bool     cb_measure_mode;

/* Layout (HUD coords), recomputed each draw. */
static int      cb_win_x, cb_win_y, cb_win_w, cb_win_h;
static int      cb_list_x, cb_list_y, cb_list_w, cb_list_h;
static int      cb_detail_x, cb_detail_y, cb_detail_w;
static int      cb_search_y;
static int      cb_close_x, cb_close_y, cb_close_w, cb_close_h;
static int      cb_cfg_x, cb_cfg_y, cb_cfg_w, cb_cfg_h;
static int      cb_lang_en_x, cb_lang_en_y, cb_lang_en_w, cb_lang_en_h;
static int      cb_lang_ru_x, cb_lang_ru_y, cb_lang_ru_w, cb_lang_ru_h;
static int      cb_copy_x, cb_copy_y, cb_copy_w, cb_copy_h;
static int      cb_grip_x, cb_grip_y;   /* bottom-right resize grip */
static unsigned cb_copy_flash_time;     /* realtime ms when Copy was last clicked */

/* Mouse tracking — raw window pixel coords as received from the OS
 * event pump. Converted to HUD coords on demand via cb_get_hud_mouse(). */
static int      cb_mouse_px, cb_mouse_py;
static int      cb_hud_scale_w, cb_hud_scale_h;
static int      cb_hud_w, cb_hud_h;
static bool     cb_mouse_inside = true;

/* Move drag state — mirrors serverbrowser.c pattern. */
static int      cb_user_x = CB_POS_DEFAULT;
static int      cb_user_y = CB_POS_DEFAULT;
static bool     cb_moving;
static int      cb_move_start_mx, cb_move_start_my;
static int      cb_move_start_x,  cb_move_start_y;

/* Search field select-all flag. Set by Ctrl+A; cleared on next
 * keystroke, paste, clear-button click, or browser close. */
static bool     cb_search_all_sel;

/* Search clear button layout (computed in cb_compute_layout). */
static int      cb_srch_clr_x, cb_srch_clr_y, cb_srch_clr_w, cb_srch_clr_h;

/* Detail-pane text fragment table. Each element represents one rendered
 * line of text in the detail pane (one cb_draw_string call). Rebuilt on
 * every real draw pass (not measure pass) when cb_frag_capture is true.
 * Used for click hit-testing, selection highlight, and substring copy. */
#define CB_MAX_FRAGS     256
#define CB_FRAG_TEXT_MAX 256

typedef struct {
    int  x, y;                   /* HUD-space origin of the line */
    int  glyph_count;            /* number of rendered glyphs */
    char text[CB_FRAG_TEXT_MAX]; /* UTF-8 copy of displayed text */
} cb_frag_t;

static cb_frag_t  cb_frags[CB_MAX_FRAGS];
static int        cb_frag_count;
static bool       cb_frag_capture; /* gate: only capture during real draw pass */

/* Detail-pane selection state. Positions are (fragment_index, glyph_offset)
 * pairs into cb_frags[]. cb_sel_has = finalized non-empty selection;
 * cb_sel_active = Mouse1 drag in progress. */
static bool cb_sel_active;
static bool cb_sel_has;
static int  cb_sel_anc_frag,  cb_sel_anc_glyph;
static int  cb_sel_foc_frag,  cb_sel_foc_glyph;

/* Tabs (Q2PRO-X 2026-04-26). All keeps the v1 flat list as the
 * baseline; Favorites is sidecar-backed; the rest are flat category
 * lists computed by cb_category_for_entry().  Stable string names
 * for cvar persistence are decoupled from these enum integers so
 * future enum reorders cannot misroute saved configs. */
typedef enum {
    CB_VIEW_ALL = 0,
    CB_VIEW_FAVORITES,
    /* Q2PRO-X 2026-04-27: quick-command tab (TZ
     * tz_2026-04-27_cvar_browser_quick_commands_and_console_execute.md
     * §1.3). Lists Q2PRO-X /video, /sound, /servers, ... in
     * EN or RU primary form depending on cb_lang_is_ru(). Rows
     * are q2prox_quick_command_t entries from the shared
     * accessor in ru_input.h, NOT q2prox_cvar_info_t. */
    CB_VIEW_COMMANDS,
    CB_VIEW_FAQ,
    CB_VIEW_DEMO,
    CB_VIEW_VISUAL,
    CB_VIEW_AUDIO,
    CB_VIEW_INPUT,
    CB_VIEW_NETWORK,
    CB_VIEW_GAMEPLAY,
    CB_VIEW_UI,
    CB_VIEW_SERVER,
    CB_VIEW_SYSTEM,
    /* Q2PRO-X 2026-07-21: grouped Debug/Отладка view. Reuses the Commands
     * group-header/collapse row machinery, but its COMMAND-type rows carry a
     * cb_entries index and are filtered/grouped by the explicit
     * q2prox_cvar_info_t.debug_group metadata (never substring guesses). */
    CB_VIEW_DEBUG,
    CB_VIEW_COUNT
} cb_view_kind_t;

static cb_view_kind_t cb_view_kind = CB_VIEW_ALL;

/* Tab strip cached layout. Recomputed in cb_compute_layout() each
 * frame. Rectangles are stored separately so they survive the
 * full-vs-short label decision and one-vs-two-row wrap. */
#define CB_TAB_PAD_X 8   /* horizontal padding inside a tab cell */
#define CB_TAB_GAP   2   /* gap between tab cells */

static int  cb_tab_x[CB_VIEW_COUNT];
static int  cb_tab_y[CB_VIEW_COUNT];
static int  cb_tab_w[CB_VIEW_COUNT];
static int  cb_tab_h[CB_VIEW_COUNT];
static int  cb_tab_strip_h;        /* total tab strip height (1 or 2 rows) */
static bool cb_tab_short_labels;   /* picked when full labels overflow */

/* Detail-pane favorite button rect (computed during draw pass and
 * cached for click handling). */
static int  cb_fav_x, cb_fav_y, cb_fav_w, cb_fav_h;
static bool cb_fav_visible;        /* true when a cvar is selected and the button drew */

/* Q2PRO-X 2026-04-27: detail-pane Execute / Выполнить button rect. */
static int  cb_exec_x, cb_exec_y, cb_exec_w, cb_exec_h;
static bool cb_exec_visible;

/* Q2PRO-X 2026-04-27: resume state used by `cvar_browser_resume`
 * after a quick-command menu opens and closes. Captured in
 * cb_save_resume_state() before suspending the browser. Placed
 * after the cb_view_kind_t typedef so the field type is known. */
static bool           cb_resume_have;
static cb_view_kind_t cb_resume_view;
static char           cb_resume_search[128];
static char           cb_resume_sel_id[128];   /* cvar name or command id */
static int            cb_resume_scroll;
static int            cb_resume_detail_scroll;
/* PO bug 4 (2026-04-27): browser language was reverting to RU after
 * a quick-command menu visit. Capture cl_console_utf8_ru at save
 * time and restore it on resume so the En/Ru selection persists
 * across the round trip. */
static int            cb_resume_lang;
static bool           cb_resume_lang_have;

/* Last-tab persistence cvars. */
static cvar_t *cb_remember_tab_cvar;
static cvar_t *cb_last_tab_cvar;

/* Forward declarations: functions referenced before their definitions. */
static int cb_glyph_count(const char *s);
static const char *cb_L_copy(void);
static void cb_clear_selection(void);
static cb_view_kind_t cb_category_for_entry(const q2prox_cvar_info_t *e);
static const char *cb_view_name(cb_view_kind_t k);
static bool cb_view_from_name(const char *s, cb_view_kind_t *out);
static const char *cb_view_label(cb_view_kind_t k, bool short_form);
static void cb_set_view(cb_view_kind_t k);

/* Q2PRO-X 2026-04-28 Phase 2: Commands view helpers.
 *
 * In CB_VIEW_COMMANDS, the left list is no longer a flat array of
 * commands.  It's a sequence of group headers + their child commands,
 * with collapsible state per group.  A separate row table
 * `cb_cmd_rows[]` tells the renderer/selection/click handlers what each
 * visible row is.  cb_sorted[] is filled with an identity mapping
 * (cb_sorted[i] = i) so the existing scroll/visible_rows/highlight code
 * keeps working without branching everywhere.
 *
 * Search-aware: when cb_search_buf is non-empty, all groups are
 * expanded and groups with zero matching commands are omitted entirely
 * (header doesn't appear).  When the search field is cleared, the
 * collapse state from cb_cmd_group_collapsed[] is reasserted.
 *
 * The cvar tabs continue to use cb_sorted[] as cvar-index lookups,
 * unchanged. */
typedef enum {
    CB_CMD_ROW_GROUP,
    CB_CMD_ROW_COMMAND,
} cb_cmd_row_type_t;

/* Q2PRO-X 1.5: the Commands tab has TWO providers.
 *
 * QUICK  — the slash navigation table in ru_input.c (`/видео` opens the
 *          video menu).  Its rows keep their existing dispatch: menu
 *          return, overlay swap, self-noop, plain command.
 * NATIVE — the engine's own registered console commands, described by
 *          src/common/q2prox_cmd_catalog.c.  Its rows NEVER dispatch;
 *          selecting one prefills the console and the user submits it.
 *
 * They are different product concepts and are kept discriminated all the
 * way through the row table, the search, the badge, the detail card and
 * the Execute action.  A native row must never reach the slash alias
 * matcher and a quick row must never be prefilled. */
typedef enum {
    CB_CMD_PROV_QUICK = 0,
    CB_CMD_PROV_NATIVE,
    CB_CMD_PROV_FAQ,
} cb_cmd_provider_t;

typedef struct {
    cb_cmd_row_type_t type;
    cb_cmd_provider_t provider;
    int data;   /* GROUP: that provider's group enum;  COMMAND: table index */
} cb_cmd_row_t;

/* Structural bound, not a policy cap.  The row table has to hold whichever
 * grouped view is widest: Debug (every cvar_info entry plus its group
 * headers) or Commands (both providers plus their headers).  cb_entries[]
 * is the larger of the two by an order of magnitude, so sizing off it with
 * headroom for headers means no view can ever be truncated.  The old value
 * was 256 with a silent `break`, which really did drop rows — together with
 * a `member_idx[64]` scratch array that hid the last 12 of the 76 AVFX
 * quick commands from the unfiltered list. */
#define CB_CMD_ROWS_MAX cb_rows_capacity
static cb_cmd_row_t *cb_cmd_rows;
static int          cb_cmd_rows_count;
/* Leaf accounting for the footer: commands, never group headers. */
static int          cb_cmd_leaf_shown;
static int          cb_cmd_leaf_total;
static bool         cb_cmd_group_collapsed[Q2PROX_QCMD_GROUP_COUNT];
static bool         cb_native_group_collapsed[Q2PX_CMDCAT_GROUP_COUNT];
/* Command-registry generation the current Commands view was built from.
 * A mod adding commands, a renderer teardown or `vid_restart` changes it
 * and the view rebuilds itself on the next frame. */
static unsigned     cb_cmd_generation;
static bool         cb_cmd_generation_have;
/* Q2PRO-X 2026-07-21 (Bugs/94): the Debug view has its OWN collapse state so a
 * group collapsed in the Commands tab does not carry into Debug (both index
 * cb_cmd_rows[] but their group enums are unrelated). */
static bool         cb_dbg_group_collapsed[Q2PROX_DBG_GROUP_COUNT];

/* Q2PRO-X 2026-04-28 review tail: group header collapse/expand is
 * mouse-only by design.  Phase 2's TZ originally asked for Enter-on-
 * header-toggles too, but PO visually accepted the current navigation
 * feel where arrow keys skip GROUP rows and only ever land on
 * COMMAND rows.  Adding keyboard selection of headers would change
 * that feel.  Decision: keep keyboard nav locked to commands;
 * headers respond to mouse click only.  If a future spec revision
 * requires keyboard parity, the change set is small (let
 * arrow-key skip stop on GROUP rows + Enter-on-group toggle in
 * cb_action_execute), but until then the current shape is the
 * accepted UX. */

static bool cb_in_commands_view(void);
static const q2prox_quick_command_t *cb_command_at(int sorted_idx);
static const cb_cmd_row_t *cb_command_row_at(int sorted_idx);

/* Q2PRO-X 2026-04-27: Execute action + resume state. */
static void cb_action_execute(void);
static void cb_save_resume_state(void);
static void cb_apply_resume_state(void);
static bool cb_console_on_top;          /* set by Execute-on-cvar; cleared on KEY_CONSOLE drop */

/* ========================================================================= */
/*  Browser-local metrics / scale helpers                                    */
/* ========================================================================= */

static int cb_round_scaled(int base, float scale, int min_value)
{
    int v = (int)floorf(base * scale + 0.5f);
    if (v < min_value)
        v = min_value;
    return v;
}

static float cb_scale_value(void)
{
    float s = cb_scale_cvar ? cb_scale_cvar->value : 1.0f;
    /* Q2PRO-X 2026-04-26: widened to 0.1..4.0 per PO request — useful
     * for fitting the long detail text on small displays (low end) and
     * for accessibility / OLED protection layouts (high end).  Rounded
     * scaling helpers keep min cell sizes >= 1 px so 0.1 is still
     * legible. */
    if (s < 0.1f) s = 0.1f;
    if (s > 4.0f) s = 4.0f;
    return s;
}

static void cb_update_metrics(void)
{
    float s = cb_scale_value();

    cb_font_w    = cb_round_scaled(CB_BASE_FONT_W, s, 1);
    cb_font_h    = cb_round_scaled(CB_BASE_FONT_H, s, 1);
    /* Q2PRO-X 2026-04-29: per-glyph X advance ~62.5% of cell width,
     * matching demo_browser.  See header comment at the top of this
     * file for why texture width and step width diverge. */
    cb_advance_w = (cb_font_w * 5 + 7) / 8;
    if (cb_advance_w < 1) cb_advance_w = 1;
    cb_row_h     = cb_font_h + cb_round_scaled(CB_BASE_ROW_PAD, s, 1);
    cb_header_h  = cb_font_h + cb_round_scaled(CB_BASE_HEADER_PAD, s, 2);
    cb_search_h  = cb_font_h + cb_round_scaled(CB_BASE_SEARCH_PAD, s, 2);
    cb_pad       = cb_round_scaled(CB_BASE_PAD, s, 3);
    cb_inner_pad = cb_round_scaled(CB_BASE_INNER_PAD, s, 2);
    cb_grip_size = cb_round_scaled(CB_BASE_GRIP_SIZE, s, 8);
    cb_min_w     = CB_BASE_MIN_W;
    // Reserve room for both tab rows and at least two rows of scrollable text.
    cb_min_h = max(CB_BASE_MIN_H, cb_header_h + cb_search_h + 2*(cb_font_h+6)
                                  + 5*cb_pad + 2*cb_row_h + 2);
}

/* Pixel geometry for the proportional-cell browser font.  A glyph occupies
 * CB_FONT_W pixels but consecutive glyphs begin CB_ADVANCE_W pixels apart;
 * every clipping/caret calculation must mirror cb_draw_string exactly. */
static int cb_text_pixel_width(int glyphs)
{
    return glyphs > 0 ? CB_FONT_W + (glyphs - 1) * CB_ADVANCE_W : 0;
}

static int cb_text_capacity(int pixels)
{
    return pixels >= CB_FONT_W
         ? 1 + (pixels - CB_FONT_W) / CB_ADVANCE_W
         : 0;
}

static int cb_button_width_for_glyphs(int glyphs)
{
    if (glyphs < 1)
        glyphs = 1;
    return glyphs * CB_FONT_W + cb_inner_pad * 2;
}

static int cb_button_text_capacity(int button_w)
{
    /* Capacity = number of glyph STEPS that fit, since text steps by
     * CB_ADVANCE_W (not CB_FONT_W).  Same convention demo_browser uses
     * in db_truncate_to_width. */
    int cap = (button_w - cb_inner_pad * 2) / CB_ADVANCE_W;
    return cap > 0 ? cap : 0;
}

static int cb_button_label_x(int button_x, int button_w, int glyphs)
{
    int text_w = glyphs * CB_FONT_W;
    int off = (button_w - text_w) / 2;
    if (off < cb_inner_pad)
        off = cb_inner_pad;
    return button_x + off;
}

static int cb_button_label_y(int button_y, int button_h)
{
    int off = (button_h - CB_FONT_H) / 2;
    if (off < 0)
        off = 0;
    return button_y + off;
}

/* ========================================================================= */
/*  Alpha / colour helpers                                                   */
/* ========================================================================= */

static inline void cb_set_color(uint32_t rgba)
{
    R_SetColor(rgba);
    R_SetAlpha(cb_ui_alpha);
}

static void cb_draw_gear_icon(int x, int y, int w, int h, uint32_t color)
{
    /* Q2PRO-X 2026-04-26: lowered the silent-skip cutoff and added a
     * 1-pixel block fallback so the button is never visually empty
     * at small scales / narrow widths.  Was: returns silently when
     * size < 5, leaving the gear button blank — visible bug at
     * cl_cvar_browser_scale 0.1 or in narrow windows where the
     * button rect packed below the threshold. */
    int size = min(w, h) - 6;
    if (size < 7)
        size = min(w, h) - 2;
    if (size < 3) {
        /* Smallest legible fallback: a single centered dot so the
         * button still has a marker. */
        int dot = max(2, min(w, h) / 3);
        int dx = x + (w - dot) / 2;
        int dy = y + (h - dot) / 2;
        R_DrawFill32(dx, dy, dot, dot, color);
        return;
    }

    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = max(1, size / 5);
    int core = max(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;

    R_DrawFill32(cx, gy, core, tooth, color);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, cy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, color);

    R_DrawFill32(gx + tooth, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + tooth, tooth, tooth, color);
    R_DrawFill32(gx + tooth, gy + size - tooth * 2, tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2, gy + size - tooth * 2, tooth, tooth, color);

    R_DrawFill32(cx, cy, core, core, color);
}

/* ========================================================================= */
/*  Registry merge                                                           */
/* ========================================================================= */

static void cb_build_entries(void)
{
    CBR_Refresh();
    cb_entries_count = CBR_CvarCount();
    cb_entries_capacity = max(CB_ENTRIES_MAX, cb_entries_count);
    cb_rows_capacity = cb_entries_capacity + CBR_CommandCount()
        + Q2PROX_QuickCommand_Count() + Q2PX_CMDCAT_GROUP_COUNT
        + Q2PROX_QCMD_GROUP_COUNT + q_countof(cb_faq_items) + q_countof(cb_faq_categories) + 64;
    cb_entries = Z_Realloc(cb_entries, cb_entries_capacity * sizeof(*cb_entries));
    cb_sorted = Z_Realloc(cb_sorted, cb_rows_capacity * sizeof(*cb_sorted));
    cb_cmd_rows = Z_Realloc(cb_cmd_rows, cb_rows_capacity * sizeof(*cb_cmd_rows));
    for (int i = 0; i < cb_entries_count; i++) cb_entries[i] = CBR_CvarAt(i);
    cb_registry_cvars = Cvar_RegistryGeneration();
    cb_registry_commands = Cmd_RegistryGeneration();
    cb_num_sorted = cb_cmd_rows_count = 0;
    cb_selected = -1;
    cb_entries_built = true;
}

void CB_Shutdown(void)
{
    CBQ_Clear(&cb_query);
    CBS_Shutdown();
    CBR_Shutdown();
    Z_Free(cb_entries); Z_Free(cb_sorted); Z_Free(cb_cmd_rows);
    cb_entries = NULL; cb_sorted = NULL; cb_cmd_rows = NULL;
    cb_entries_count = cb_num_sorted = cb_cmd_rows_count = 0;
    cb_entries_built = false;
}

/* ========================================================================= */
/*  Filter + sort                                                            */
/* ========================================================================= */

static int cb_stricmp(const char *a, const char *b)
{
    return Q_stricmp(a, b);
}

static bool cb_starts_with_ci(const char *s, const char *prefix, int prefix_len)
{
    for (int i = 0; i < prefix_len; i++) {
        if (!s[i])
            return false;
        if (Q_tolower(s[i]) != Q_tolower(prefix[i]))
            return false;
    }
    return true;
}

/* Add keyboard-layout alternatives without changing the original query.
 * All tabs and metadata use the same union, so Russian names/descriptions
 * continue matching even when an English-key interpretation also exists. */
static bool cb_search_contains(const char *s, const char *query)
{
    if (CBQ_ContainsCI(s, query)) return true;
    for (int i = 0; i < cb_query.count; i++)
        if (CBQ_ContainsCI(s, cb_query.alternates[i])) return true;
    return false;
}

static bool cb_search_prefix(const char *s, const char *query, int length)
{
    if (cb_starts_with_ci(s, query, length)) return true;
    for (int i = 0; i < cb_query.count; i++) {
        const char *alt = cb_query.alternates[i];
        if (cb_starts_with_ci(s, alt, strlen(alt))) return true;
    }
    return false;
}

/* qsort comparator over cb_entries[] indices — alphabetical by name.
 * Used to sort the sub-groups (prefix bucket, contains bucket) in order. */
static int cb_cmp_entries(const void *pa, const void *pb)
{
    int ia = *(const int *)pa;
    int ib = *(const int *)pb;
    return cb_stricmp(cb_entries[ia]->name, cb_entries[ib]->name);
}

/* ========================================================================= */
/*  Tab name / label helpers + category classifier                           */
/* ========================================================================= */

/* Stable on-disk string names for cl_cvar_browser_last_tab.  Decoupled
 * from cb_view_kind_t integer values so future enum reorders cannot
 * misroute saved configs. */
static const char *cb_view_name(cb_view_kind_t k)
{
    switch (k) {
    case CB_VIEW_ALL:        return "all";
    case CB_VIEW_FAVORITES:  return "favorites";
    case CB_VIEW_FAQ:        return "faq";
    case CB_VIEW_COMMANDS:   return "commands";
    case CB_VIEW_DEMO:       return "demo";
    case CB_VIEW_VISUAL:     return "visual";
    case CB_VIEW_AUDIO:      return "audio";
    case CB_VIEW_INPUT:      return "input";
    case CB_VIEW_NETWORK:    return "network";
    case CB_VIEW_GAMEPLAY:   return "gameplay";
    case CB_VIEW_UI:         return "ui";
    case CB_VIEW_SERVER:     return "server";
    case CB_VIEW_SYSTEM:     return "system";
    case CB_VIEW_DEBUG:      return "debug";
    default:                 return "all";
    }
}

static bool cb_view_from_name(const char *s, cb_view_kind_t *out)
{
    if (!s || !*s) {
        if (out) *out = CB_VIEW_ALL;
        return true;
    }
    for (int k = 0; k < CB_VIEW_COUNT; k++) {
        if (!Q_stricmp(s, cb_view_name((cb_view_kind_t)k))) {
            if (out) *out = (cb_view_kind_t)k;
            return true;
        }
    }
    return false;
}

/* User-facing labels.  Short forms used when the full strip overflows
 * even with two-row wrapping is unnecessary; the layout pass picks
 * one mode globally per redraw. EN-only — RU localization runs
 * through cb_view_label_localized(). */
static const char *cb_view_label_en(cb_view_kind_t k, bool short_form)
{
    switch (k) {
    case CB_VIEW_ALL:        return short_form ? "All"   : "All";
    case CB_VIEW_FAVORITES:  return short_form ? "Fav"   : "Favorites";
    case CB_VIEW_FAQ:        return "FAQ";
    case CB_VIEW_COMMANDS:   return short_form ? "Cmds"  : "Commands";
    case CB_VIEW_DEMO:       return short_form ? "Demo"  : "Demo";
    case CB_VIEW_VISUAL:     return short_form ? "Vis"   : "Visual";
    case CB_VIEW_AUDIO:      return short_form ? "Aud"   : "Audio";
    case CB_VIEW_INPUT:      return short_form ? "Input" : "Input";
    case CB_VIEW_NETWORK:    return short_form ? "Net"   : "Network";
    case CB_VIEW_GAMEPLAY:   return short_form ? "Game"  : "Gameplay";
    case CB_VIEW_UI:         return short_form ? "HUD"   : "HUD/UI";
    case CB_VIEW_SERVER:     return short_form ? "Srv"   : "Server";
    case CB_VIEW_SYSTEM:     return short_form ? "Sys"   : "System";
    case CB_VIEW_DEBUG:      return short_form ? "Dbg"   : "Debug";
    default:                 return "?";
    }
}

/* Q2PRO-X 2026-04-27 (TZ §2 "Russian Cvar Browser Chrome"):
 * Russian tab labels.  Cvar browser source file is UTF-8 (matches
 * the existing `cb_L_copy` etc. localized strings), so Cyrillic
 * glyphs are written as native UTF-8 literals — encoding them as
 * CP1251 hex would render as `?` because the browser's draw path
 * expects UTF-8 here. */
static const char *cb_view_label_ru(cb_view_kind_t k, bool short_form)
{
    switch (k) {
    case CB_VIEW_ALL:        return short_form ? "Все"      : "Все";
    case CB_VIEW_FAVORITES:  return short_form ? "Избр"     : "Избранное";
    case CB_VIEW_FAQ:        return "ЧаВо";
    case CB_VIEW_COMMANDS:   return short_form ? "Ком"      : "Команды";
    case CB_VIEW_DEMO:       return short_form ? "Демо"     : "Демо";
    case CB_VIEW_VISUAL:     return short_form ? "Грф"      : "Графика";
    case CB_VIEW_AUDIO:      return short_form ? "Звук"     : "Звук";
    case CB_VIEW_INPUT:      return short_form ? "Ввод"     : "Ввод";
    case CB_VIEW_NETWORK:    return short_form ? "Сеть"     : "Сеть";
    case CB_VIEW_GAMEPLAY:   return short_form ? "Игра"     : "Игра";
    case CB_VIEW_UI:         return short_form ? "HUD"      : "HUD/UI";
    case CB_VIEW_SERVER:     return short_form ? "Серв"     : "Сервер";
    case CB_VIEW_SYSTEM:     return short_form ? "Сист"     : "Система";
    case CB_VIEW_DEBUG:      return short_form ? "Отл"      : "Отладка";
    default:                 return "?";
    }
}

static bool cb_lang_is_ru(void);
static const char *cb_view_label(cb_view_kind_t k, bool short_form)
{
    return cb_lang_is_ru() ? cb_view_label_ru(k, short_form)
                           : cb_view_label_en(k, short_form);
}

/* ========================================================================= */
/*  Q2PRO-X 2026-04-27: Commands view dispatch                                */
/* ========================================================================= */

static bool cb_in_commands_view(void)
{
    return cb_view_kind == CB_VIEW_COMMANDS;
}

/* Q2PRO-X 2026-07-21: the grouped Debug view reuses the Commands row machinery
 * (cb_cmd_rows[] group/leaf rows, cb_cmd_group_collapsed[], cb_sorted[i]=i). */
static bool cb_in_debug_view(void)
{
    return cb_view_kind == CB_VIEW_DEBUG;
}

static bool cb_is_grouped_view(void)
{
    return cb_in_commands_view() || cb_in_debug_view() || cb_view_kind == CB_VIEW_FAQ;
}

static const cb_cmd_row_t *cb_command_row_at(int sorted_idx)
{
    if (!cb_is_grouped_view()) return NULL;
    if (sorted_idx < 0 || sorted_idx >= cb_cmd_rows_count) return NULL;
    return &cb_cmd_rows[sorted_idx];
}

static const cb_faq_t *cb_faq_at(int row)
{
    if (row < 0 || row >= cb_num_sorted) return NULL;
    int i;
    if (cb_view_kind == CB_VIEW_ALL) {
        i = cb_sorted[row] - cb_entries_count;
    } else {
        const cb_cmd_row_t *item = cb_command_row_at(row);
        if (!item || item->provider != CB_CMD_PROV_FAQ || item->type != CB_CMD_ROW_COMMAND)
            return NULL;
        i = item->data;
    }
    return i >= 0 && i < q_countof(cb_faq_items) ? &cb_faq_items[i] : NULL;
}

static const q2prox_quick_command_t *cb_command_at(int sorted_idx)
{
    if (sorted_idx < 0 || sorted_idx >= cb_num_sorted) return NULL;
    if (cb_view_kind == CB_VIEW_ALL) {
        int id = cb_sorted[sorted_idx];
        return id < 0 && !(id & 1) ? Q2PROX_QuickCommand_Get((-2-id)/2) : NULL;
    }
    if (!cb_in_commands_view()) return NULL;
    const cb_cmd_row_t *row = cb_command_row_at(sorted_idx);
    if (!row || row->type != CB_CMD_ROW_COMMAND) return NULL;
    if (row->provider != CB_CMD_PROV_QUICK) return NULL;
    return Q2PROX_QuickCommand_Get(row->data);
}

/* The native-catalog half of the same lookup.  Exactly one of
 * cb_command_at() / cb_native_at() can answer for any given row. */
static const q2px_cmdcat_entry_t *cb_native_at(int sorted_idx)
{
    if (sorted_idx < 0 || sorted_idx >= cb_num_sorted) return NULL;
    if (cb_view_kind == CB_VIEW_ALL) {
        int id = cb_sorted[sorted_idx];
        return id < 0 && (id & 1) ? CBR_CommandAt((-1-id)/2) : NULL;
    }
    if (!cb_in_commands_view()) return NULL;
    const cb_cmd_row_t *row = cb_command_row_at(sorted_idx);
    if (!row || row->type != CB_CMD_ROW_COMMAND) return NULL;
    if (row->provider != CB_CMD_PROV_NATIVE) return NULL;
    return CBR_CommandAt(row->data);
}

static bool cb_row_is_command(int index)
{
    return cb_native_at(index) || cb_command_at(index);
}

/* Resolve the cvar_info entry for a sorted row.  In the grouped Debug view a
 * COMMAND-type row's `data` is a cb_entries index; GROUP rows resolve to NULL.
 * In plain cvar views cb_sorted[] holds cb_entries indices directly. Commands
 * view rows are not cvars and resolve to NULL. */
static const q2prox_cvar_info_t *cb_entry_at(int sorted_idx)
{
    if (sorted_idx < 0 || sorted_idx >= cb_num_sorted) return NULL;
    if (cb_in_commands_view() || cb_view_kind == CB_VIEW_FAQ) return NULL;
    if (cb_in_debug_view()) {
        const cb_cmd_row_t *row = cb_command_row_at(sorted_idx);
        if (!row || row->type != CB_CMD_ROW_COMMAND) return NULL;
        if (row->data < 0 || row->data >= cb_entries_count) return NULL;
        return cb_entries[row->data];
    }
    int id = cb_sorted[sorted_idx];
    return id >= 0 && id < cb_entries_count ? cb_entries[id] : NULL;
}

/* Display name shown in the left list pane for a row. For cvars this
 * is the cvar name; for commands it is the localized primary command
 * (`/video` or `/видео`).  Phase 2 follow-up: ru_primary_utf8 is
 * already UTF-8 in the table (was CP1251 in Phase 1). */
static const char *cb_row_display_name(int sorted_idx)
{
    const cb_faq_t *faq = cb_faq_at(sorted_idx);
    if (faq) return faq->text[cb_lang_is_ru()].question;
    if (cb_row_is_command(sorted_idx)) {
        const q2px_cmdcat_entry_t *n = cb_native_at(sorted_idx);
        /* Native rows show the canonical command name with no slash — the
         * absence of the slash is itself the first hint that this is a real
         * console command and not a `/`-shortcut. */
        if (n) return n->name;
        const q2prox_quick_command_t *c = cb_command_at(sorted_idx);
        if (!c) return "";
        return cb_lang_is_ru() ? c->ru_primary_utf8 : c->en_primary;
    }
    const q2prox_cvar_info_t *e = cb_entry_at(sorted_idx);
    return e ? e->name : "";
}

/* What the list shows instead of a title when a catalog row's command is
 * not registered in this build.  One owner so the renderer and the
 * in-binary fixture cannot disagree about the wording. */
static const char *cb_unavailable_text(void)
{
    return cb_lang_is_ru() ? "(недоступна в этой сборке)"
                           : "(not available in this build)";
}

/* Right-column subtitle / value for a row. For cvars: live cvar
 * value. For commands: localized title (e.g. "Video menu"). */
static const char *cb_row_display_value(int sorted_idx)
{
    if (cb_row_is_command(sorted_idx)) {
        const q2px_cmdcat_entry_t *n = cb_native_at(sorted_idx);
        if (n) {
            if (!Q2PX_CmdCatalog_Available(n))
                return cb_unavailable_text();
            return cb_lang_is_ru() ? n->ru_title : n->en_title;
        }
        const q2prox_quick_command_t *c = cb_command_at(sorted_idx);
        if (!c) return "";
        return cb_lang_is_ru() ? c->ru_title_utf8 : c->en_title;
    }
    const q2prox_cvar_info_t *e = cb_entry_at(sorted_idx);
    if (!e || !e->name) return "";
    cvar_t *v = Cvar_FindVar(e->name);
    return v ? v->string
             : (cb_lang_is_ru() ? "(не зарегистрирован)" : "(not registered)");
}

/* Stable id used for selection persistence. cvar name for cvars,
 * command id for commands. */
static const char *cb_row_stable_id(int sorted_idx)
{
    const cb_faq_t *faq = cb_faq_at(sorted_idx);
    if (faq) return faq->id;
    if (cb_row_is_command(sorted_idx)) {
        /* Namespaced so a quick id and a catalog id can never collide in
         * the resume / selection-restore lookups, whatever either table
         * grows into later. */
        static char idbuf[160];
        const q2px_cmdcat_entry_t *n = cb_native_at(sorted_idx);
        if (n && n->id) {
            Q_snprintf(idbuf, sizeof(idbuf), "native:%s", n->id);
            return idbuf;
        }
        const q2prox_quick_command_t *c = cb_command_at(sorted_idx);
        if (c && c->id) {
            Q_snprintf(idbuf, sizeof(idbuf), "quick:%s", c->id);
            return idbuf;
        }
        return "";
    }
    const q2prox_cvar_info_t *e = cb_entry_at(sorted_idx);
    return (e && e->name) ? e->name : "";
}

/* Prefix match helpers — case-insensitive over cvar names which are
 * always ASCII. Inline-strncasecmp implementation; no UTF-8 concerns. */
static bool cb_name_eq(const char *name, const char *exact)
{
    return name && exact && !Q_stricmp(name, exact);
}

static bool cb_name_prefix(const char *name, const char *pfx)
{
    if (!name || !pfx) return false;
    size_t n = strlen(pfx);
    return Q_strncasecmp(name, pfx, n) == 0;
}

/* Category classifier. Order matters — exact-name overrides first,
 * then prefix rules. Browser-local; q2prox_cvar_info_t is unchanged.
 *
 * Taxonomy decisions (for PO taste review, see landed report):
 *   - cl_serverbrowser_* → Network (browser is a network tool)
 *   - cl_weaponfx_vis_* → Visual (rendering effect, not gameplay)
 *   - cl_zoom_* → Input (zoom is a player control)
 *   - scr_* (excl scr_demobar) → HUD/UI (screen chrome)
 *   - mvd_* → Demo (broadcast playback IS demo for clients)
 *   - q2pro-x menu / config / language cvars → HUD/UI
 *   - cl_q2prox_audio_*, cl_demoplayer_volume → Audio
 *   - rate / qport / cl_maxfps → Network
 *   - everything genuinely unmatched → System (fallback). */
static cb_view_kind_t cb_category_for_entry(const q2prox_cvar_info_t *e)
{
    if (!e || !e->name || !*e->name) return CB_VIEW_SYSTEM;
    const char *n = e->name;

    /* ---- Exact-name overrides (regardless of prefix) ---- */
    if (cb_name_eq(n, "scr_demobar"))         return CB_VIEW_DEMO;
    if (cb_name_eq(n, "timedemo"))            return CB_VIEW_DEMO;
    if (cb_name_eq(n, "ui_listalldemos"))     return CB_VIEW_DEMO;
    if (cb_name_eq(n, "ui_sortdemos"))        return CB_VIEW_DEMO;

    if (cb_name_eq(n, "win_mute_on_lost_focus")) return CB_VIEW_AUDIO;
    if (cb_name_eq(n, "cl_demoplayer_volume"))   return CB_VIEW_AUDIO;
    /* PO 2026-06-04 sound-volume menu reorg — `cl_avfx_weapon_snow_steam_audio`
     * does not start with `cl_avfx_audio_`, so the prefix walker below would
     * route it to Visual.  It is an AUDIO gate (steam-hiss sound for hot
     * weapon hits on snow) and lives in `q2prox_avfxvol`, so force Audio. */
    if (cb_name_eq(n, "cl_avfx_weapon_snow_steam_audio")) return CB_VIEW_AUDIO;

    if (cb_name_eq(n, "sensitivity"))         return CB_VIEW_INPUT;
    if (cb_name_eq(n, "freelook"))            return CB_VIEW_INPUT;
    if (cb_name_eq(n, "lookspring"))          return CB_VIEW_INPUT;
    if (cb_name_eq(n, "lookstrafe"))          return CB_VIEW_INPUT;
    if (cb_name_eq(n, "cl_anglespeedkey"))    return CB_VIEW_INPUT;
    /* Mouse cvars without the m_ prefix: source mode and its session log. */
    if (cb_name_eq(n, "cl_mouse_behavior_mode")) return CB_VIEW_INPUT;
    if (cb_name_eq(n, "cl_mouse_debug"))      return CB_VIEW_INPUT;

    if (cb_name_eq(n, "rate"))                return CB_VIEW_NETWORK;
    if (cb_name_eq(n, "qport"))               return CB_VIEW_NETWORK;
    if (cb_name_eq(n, "protocol"))            return CB_VIEW_NETWORK;
    if (cb_name_eq(n, "cl_protocol"))         return CB_VIEW_NETWORK;
    if (cb_name_eq(n, "cl_maxfps"))           return CB_VIEW_NETWORK;
    if (cb_name_eq(n, "cl_packetdup"))        return CB_VIEW_NETWORK;

    if (cb_name_eq(n, "deathmatch"))          return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "dmflags"))             return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "fraglimit"))           return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "timelimit"))           return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "skill"))               return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "spectator"))           return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "gender"))              return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "gender_auto"))         return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "skin"))                return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "name"))                return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "fov"))                 return CB_VIEW_GAMEPLAY;
    if (cb_name_eq(n, "hand"))                return CB_VIEW_GAMEPLAY;

    if (cb_name_eq(n, "password"))            return CB_VIEW_SERVER;
    if (cb_name_eq(n, "public"))              return CB_VIEW_SERVER;
    if (cb_name_eq(n, "maxclients"))          return CB_VIEW_SERVER;
    if (cb_name_eq(n, "maxspectators"))       return CB_VIEW_SERVER;
    if (cb_name_eq(n, "hostname"))            return CB_VIEW_SERVER;
    if (cb_name_eq(n, "mapname"))             return CB_VIEW_SERVER;

    if (cb_name_eq(n, "developer"))           return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "version"))             return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "z_perturb"))           return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "showpackets"))         return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "showdrop"))            return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "showclamp"))           return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "timegraph"))           return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "netgraph"))            return CB_VIEW_SYSTEM;
    if (cb_name_eq(n, "logfile"))             return CB_VIEW_SYSTEM;

    if (cb_name_eq(n, "usefog"))              return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "fogdensity"))          return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "foghue"))              return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "fogsaturation"))       return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "foglightness"))        return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_rail"))             return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_noglow"))           return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_particles"))        return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_bullet_impact_smoke")) return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_blend"))            return CB_VIEW_VISUAL;
    if (cb_name_eq(n, "cl_own_blood"))        return CB_VIEW_VISUAL;

    /* ---- Prefix rules ---- */

    /* Demo browser / index / playlist / analytics / item timers / mvd. */
    if (cb_name_prefix(n, "cl_demo_browser_"))        return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "cl_demo_index_"))          return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "cl_demoplayer_"))          return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "cl_demo_analytics_"))      return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "cl_demo_item_timers_"))    return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "cl_demo_visual_"))         return CB_VIEW_DEMO;
    if (cb_name_prefix(n, "mvd_"))                    return CB_VIEW_DEMO;

    /* Audio: OpenAL, OGG, voice, raw sound api. */
    if (cb_name_prefix(n, "s_"))                      return CB_VIEW_AUDIO;
    if (cb_name_prefix(n, "al_"))                     return CB_VIEW_AUDIO;
    if (cb_name_prefix(n, "ogg_"))                    return CB_VIEW_AUDIO;
    if (cb_name_prefix(n, "vc_"))                     return CB_VIEW_AUDIO;
    if (cb_name_prefix(n, "cl_avfx_audio_"))          return CB_VIEW_AUDIO;

    /* Input: mouse / generic input. */
    if (cb_name_prefix(n, "m_"))                      return CB_VIEW_INPUT;
    if (cb_name_prefix(n, "in_"))                     return CB_VIEW_INPUT;
    if (cb_name_prefix(n, "cl_zoom_"))                return CB_VIEW_INPUT;

    /* Network. */
    if (cb_name_prefix(n, "net_"))                    return CB_VIEW_NETWORK;
    if (cb_name_prefix(n, "cl_net_"))                 return CB_VIEW_NETWORK;
    /* Ping adaptation is a network preference; only its `_debug` control is
     * additionally tagged into the Debug tab through explicit cvar-info
     * metadata, never through a name heuristic. */
    if (cb_name_prefix(n, "cl_ping_adapt"))           return CB_VIEW_NETWORK;
    /* Q2PRO-X 1.5 Network God and its Network Lab are ordinary network
     * preferences, including the HUD ones: the status strip is a network
     * readout, not a UI feature of its own.  Only the `_debug` controls are
     * additionally tagged into the Debug tab, and that happens through explicit
     * cvar-info metadata rather than a name heuristic. */
    if (cb_name_prefix(n, "cl_network_god_"))         return CB_VIEW_NETWORK;
    if (cb_name_prefix(n, "cl_network_lab_"))         return CB_VIEW_NETWORK;
    if (cb_name_prefix(n, "cl_serverbrowser_"))       return CB_VIEW_NETWORK;
    if (cb_name_prefix(n, "allow_download"))          return CB_VIEW_NETWORK;

    /* Gameplay / movement / prediction / laghax. */
    if (cb_name_prefix(n, "cl_predict"))              return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_laghax"))               return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_movement_"))            return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_step_"))                return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_fixedmove"))            return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_opentdm_"))             return CB_VIEW_GAMEPLAY;
    if (cb_name_prefix(n, "cl_player_"))              return CB_VIEW_GAMEPLAY;

    /* Visual: renderer, video, OLED, weapon FX visuals, vis toggles. */
    if (cb_name_prefix(n, "gl_"))                     return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "r_"))                      return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "vid_"))                    return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "hqx_"))                    return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "cl_vis_"))                 return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "cl_item_jelly"))           return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "cl_weaponfx_vis_"))        return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "cl_avfx_"))                return CB_VIEW_VISUAL;
    if (cb_name_prefix(n, "scr_oled_"))               return CB_VIEW_VISUAL;

    /* HUD/UI: screen chrome, console, crosshair, q2prox menu / config. */
    if (cb_name_prefix(n, "scr_"))                    return CB_VIEW_UI;
    if (cb_name_prefix(n, "ui_"))                     return CB_VIEW_UI;
    if (cb_name_prefix(n, "con_"))                    return CB_VIEW_UI;
    if (cb_name_prefix(n, "ch_"))                     return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_q2prox_menu_"))         return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_q2prox_cfg_"))          return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_console_utf8"))         return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_cvar_browser_"))        return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_modhelp_"))             return CB_VIEW_UI;
    if (cb_name_prefix(n, "cl_opentdm_team_hud_"))    return CB_VIEW_UI;
    /* Q2PRO-X 1.5 Performance & Budget HUD — an ordinary user-facing HUD
     * preference, so it belongs to HUD/UI.  It is deliberately NOT tagged into
     * the Debug tab: the widget is a normal setting, not a diagnostic. */
    if (cb_name_prefix(n, "cl_perf_hud"))             return CB_VIEW_UI;

    /* Server. */
    if (cb_name_prefix(n, "sv_"))                     return CB_VIEW_SERVER;
    if (cb_name_prefix(n, "rcon_"))                   return CB_VIEW_SERVER;

    /* System / filesystem / process / common. */
    if (cb_name_prefix(n, "com_"))                    return CB_VIEW_SYSTEM;
    if (cb_name_prefix(n, "fs_"))                     return CB_VIEW_SYSTEM;
    if (cb_name_prefix(n, "sys_"))                    return CB_VIEW_SYSTEM;

    /* Default: System catch-all so nothing is silently dropped. */
    return CB_VIEW_SYSTEM;
}

/* Tab gate predicate. Returns true if entry `i` should be visible
 * under the given tab. CBS lookup is case-insensitive (cvar names). */
static bool cb_entry_passes_tab(int i, cb_view_kind_t k)
{
    if (k == CB_VIEW_ALL) return true;
    const q2prox_cvar_info_t *e = cb_entries[i];
    if (!e) return false;
    if (k == CB_VIEW_FAVORITES)
        return CBS_IsFavorite(e->name);
    return cb_category_for_entry(e) == k;
}

/* Q2PRO-X 2026-04-28 Phase 2: Commands view rebuild. Indices stored in
 * cb_sorted[] are quick_commands table indices (NOT cb_entries
 * indices).  Search matches EN/RU primary, EN/RU title, EN/RU desc,
 * and the alias CSV strings (which contain every accepted alias
 * separated by `, `).  Uses cb_utf8_contains_ci so Cyrillic queries
 * are case-folded too — typing `видео` and `Видео` both find the
 * /видео row. */
static bool cb_cmd_search_matches(const q2prox_quick_command_t *c,
                                  const char *q, int qlen)
{
    if (qlen <= 0) return true;
    if (cb_search_contains(c->en_primary,      q)) return true;
    if (cb_search_contains(c->ru_primary_utf8, q)) return true;
    if (cb_search_contains(c->en_title,        q)) return true;
    if (cb_search_contains(c->ru_title_utf8,   q)) return true;
    if (cb_search_contains(c->en_desc,         q)) return true;
    if (cb_search_contains(c->ru_desc_utf8,    q)) return true;
    if (cb_search_contains(c->en_aliases_csv,  q)) return true;
    if (cb_search_contains(c->ru_aliases_csv,  q)) return true;
    return false;
}

/* Search over a native catalog row.  Everything the card can show is
 * searchable, which is what makes the TZ's acceptance queries work:
 * `writeconfig` (name), `конфиг` (RU title), `сохран` / `привяз` (RU
 * description) and `bindings` (syntax and the option list). */
static bool cb_native_search_matches(const q2px_cmdcat_entry_t *e,
                                     const char *q, int qlen)
{
    if (qlen <= 0) return true;
    if (cb_search_contains(e->name,       q)) return true;
    if (cb_search_contains(e->id,         q)) return true;
    if (cb_search_contains(e->en_title,   q)) return true;
    if (cb_search_contains(e->ru_title,   q)) return true;
    if (cb_search_contains(e->en_desc,    q)) return true;
    if (cb_search_contains(e->ru_desc,    q)) return true;
    if (cb_search_contains(e->syntax,     q)) return true;
    if (cb_search_contains(e->example,    q)) return true;
    if (cb_search_contains(e->variants,   q)) return true;
    if (cb_search_contains(e->en_options, q)) return true;
    if (cb_search_contains(e->ru_options, q)) return true;
    if (cb_search_contains(Q2PX_CmdCatalog_GroupNameEN(e->group), q)) return true;
    if (cb_search_contains(Q2PX_CmdCatalog_GroupNameRU(e->group), q)) return true;
    if (cb_search_contains(Q2PX_CmdCatalog_RiskNameEN(e->risk), q)) return true;
    if (cb_search_contains(Q2PX_CmdCatalog_RiskNameRU(e->risk), q)) return true;
    return false;
}

/* One-time complaint if the structural row bound is ever reached.  It is
 * sized well above any possible content, so this can only fire if a table
 * grew past cb_entries[] — and then the user is told, instead of silently
 * losing the tail the way the old 256/64 caps did. */
static void cb_cmd_emit_row(cb_cmd_provider_t prov, cb_cmd_row_type_t type, int data)
{
    if (cb_cmd_rows_count >= CB_CMD_ROWS_MAX) {
        static bool warned;
        if (!warned) {
            warned = true;
            Com_WPrintf("cvar_browser: command row table full at %d rows; "
                        "the list is incomplete.\n", (int)CB_CMD_ROWS_MAX);
        }
        return;
    }
    cb_cmd_rows[cb_cmd_rows_count++] = (cb_cmd_row_t){
        .type = type, .provider = prov, .data = data,
    };
}

/* Build the visible row table for the Commands view from BOTH providers:
 * first the slash quick-command table from ru_input.c, then the native
 * console-command catalog.  Each provider contributes its own group
 * headers with its own collapse state, in declaration order.
 *
 * Search-aware: when cb_search_buf is non-empty all groups are forced
 * expanded and groups with zero matches are skipped entirely (no orphan
 * headers).  When the search is cleared, the per-group collapse state is
 * honoured again.
 *
 * No scratch member array and no row cap: membership is decided by a
 * counting pass over the provider's table and then re-walked to emit, so
 * a group of any size lands whole.  The previous implementation kept at
 * most 64 members per group and stopped emitting at 256 rows, which is
 * why the last 12 of the 76 AVFX quick commands were unreachable. */
static void cb_rebuild_sorted_commands(void)
{
    CBQ_Build(&cb_query, cb_search_buf);
    const int quick_total  = Q2PROX_QuickCommand_Count();
    const int native_total = CBR_CommandCount();
    bool searching = (cb_search_len > 0);

    /* Capture the currently-selected stable id (provider-namespaced) so we
     * can restore the cursor onto the same row after the rebuild. */
    char saved_id[160] = "";
    {
        const char *prev = (cb_selected >= 0 && cb_selected < cb_num_sorted)
                         ? cb_row_stable_id(cb_selected) : NULL;
        if (prev) Q_strlcpy(saved_id, prev, sizeof(saved_id));
    }

    cb_cmd_rows_count = 0;
    cb_cmd_leaf_shown = 0;
    cb_cmd_leaf_total = quick_total + native_total;

    /* ---- provider 1: slash quick commands ---- */
    for (int g = 0; g < Q2PROX_QCMD_GROUP_COUNT; g++) {
        int member_n = 0;
        for (int i = 0; i < quick_total; i++) {
            const q2prox_quick_command_t *c = Q2PROX_QuickCommand_Get(i);
            if (!c || (int)c->group != g) continue;
            if (searching && !cb_cmd_search_matches(c, cb_search_buf, cb_search_len))
                continue;
            member_n++;
        }
        if (member_n == 0) continue;
        cb_cmd_leaf_shown += member_n;

        cb_cmd_emit_row(CB_CMD_PROV_QUICK, CB_CMD_ROW_GROUP, g);

        if (!(searching || !cb_cmd_group_collapsed[g]))
            continue;
        for (int i = 0; i < quick_total; i++) {
            const q2prox_quick_command_t *c = Q2PROX_QuickCommand_Get(i);
            if (!c || (int)c->group != g) continue;
            if (searching && !cb_cmd_search_matches(c, cb_search_buf, cb_search_len))
                continue;
            cb_cmd_emit_row(CB_CMD_PROV_QUICK, CB_CMD_ROW_COMMAND, i);
        }
    }

    /* ---- provider 2: native console commands ---- */
    for (int g = 0; g < Q2PX_CMDCAT_GROUP_COUNT; g++) {
        int member_n = 0;
        for (int i = 0; i < native_total; i++) {
            const q2px_cmdcat_entry_t *e = CBR_CommandAt(i);
            if (!e || (int)e->group != g) continue;
            if (searching && !cb_native_search_matches(e, cb_search_buf, cb_search_len))
                continue;
            member_n++;
        }
        if (member_n == 0) continue;
        cb_cmd_leaf_shown += member_n;

        cb_cmd_emit_row(CB_CMD_PROV_NATIVE, CB_CMD_ROW_GROUP, g);

        if (!(searching || !cb_native_group_collapsed[g]))
            continue;
        for (int i = 0; i < native_total; i++) {
            const q2px_cmdcat_entry_t *e = CBR_CommandAt(i);
            if (!e || (int)e->group != g) continue;
            if (searching && !cb_native_search_matches(e, cb_search_buf, cb_search_len))
                continue;
            cb_cmd_emit_row(CB_CMD_PROV_NATIVE, CB_CMD_ROW_COMMAND, i);
        }
    }

    /* Identity mapping into cb_sorted[] keeps the rest of the list /
     * scroll / highlight pipeline unchanged. */
    for (int i = 0; i < cb_cmd_rows_count; i++) cb_sorted[i] = i;
    cb_num_sorted = cb_cmd_rows_count;

    /* The view now matches this registry generation. */
    cb_cmd_generation      = Q2PX_CmdCatalog_Generation();
    cb_cmd_generation_have = true;

    /* Restore selection by id. If the id is now hidden (collapsed
     * group) or filtered out by search, fall back to the first
     * COMMAND row, then to row 0 if no COMMAND row exists. */
    int restored = -1;
    if (saved_id[0]) {
        for (int i = 0; i < cb_cmd_rows_count; i++) {
            if (cb_cmd_rows[i].type != CB_CMD_ROW_COMMAND) continue;
            /* cb_row_stable_id() reads cb_cmd_rows[], which is already
             * rebuilt, so this resolves against the NEW layout. */
            const char *id = cb_row_stable_id(i);
            if (id && !strcmp(id, saved_id)) {
                restored = i;
                break;
            }
        }
    }
    cb_selected = restored;
    if (cb_selected < 0) {
        for (int i = 0; i < cb_cmd_rows_count; i++) {
            if (cb_cmd_rows[i].type == CB_CMD_ROW_COMMAND) {
                cb_selected = i;
                break;
            }
        }
    }
    if (cb_selected < 0 && cb_cmd_rows_count > 0) cb_selected = 0;

    cb_scroll = 0;
    cb_clear_selection();
}

/* Q2PRO-X 2026-07-21: grouped Debug view rebuild.  Same row/collapse model as
 * Commands (cb_cmd_rows[], cb_sorted[i]=i), but COMMAND rows carry cb_entries
 * indices and membership is the explicit debug_group metadata (not substrings). */
static bool cb_debug_search_matches(const q2prox_cvar_info_t *e,
                                    const char *q, int qlen)
{
    if (qlen <= 0) return true;
    if (cb_search_contains(e->name, q)) return true;
    if (cb_search_contains(e->desc, q)) return true;
    if (e->desc_ru && cb_search_contains(e->desc_ru, q)) return true;
    return false;
}

static void cb_rebuild_sorted_debug(void)
{
    CBQ_Build(&cb_query, cb_search_buf);
    bool searching = (cb_search_len > 0);

    char saved_name[128] = "";
    {
        const q2prox_cvar_info_t *prev = cb_entry_at(cb_selected);
        if (prev && prev->name) Q_strlcpy(saved_name, prev->name, sizeof(saved_name));
    }

    cb_cmd_rows_count = 0;
    /* Leaf accounting so the footer counts cvars, not header rows. */
    cb_cmd_leaf_shown = 0;
    cb_cmd_leaf_total = 0;
    for (int i = 0; i < cb_entries_count; i++) {
        const q2prox_cvar_info_t *e = cb_entries[i];
        if (e && (int)e->debug_group >= 1) cb_cmd_leaf_total++;
    }
    for (int g = 1; g < Q2PROX_DBG_GROUP_COUNT; g++) {
        int member_n = 0;
        for (int i = 0; i < cb_entries_count; i++) {
            const q2prox_cvar_info_t *e = cb_entries[i];
            if (!e || (int)e->debug_group != g) continue;
            if (searching && !cb_debug_search_matches(e, cb_search_buf, cb_search_len))
                continue;
            member_n++;
        }
        if (member_n == 0) continue;
        cb_cmd_leaf_shown += member_n;
        cb_cmd_emit_row(CB_CMD_PROV_QUICK, CB_CMD_ROW_GROUP, g);

        bool expanded = searching || !cb_dbg_group_collapsed[g];
        if (expanded) {
            for (int i = 0; i < cb_entries_count; i++) {
                const q2prox_cvar_info_t *e = cb_entries[i];
                if (!e || (int)e->debug_group != g) continue;
                if (searching && !cb_debug_search_matches(e, cb_search_buf, cb_search_len))
                    continue;
                cb_cmd_emit_row(CB_CMD_PROV_QUICK, CB_CMD_ROW_COMMAND, i);
            }
        }
    }

    for (int i = 0; i < cb_cmd_rows_count; i++) cb_sorted[i] = i;
    cb_num_sorted = cb_cmd_rows_count;

    cb_selected = -1;
    if (saved_name[0]) {
        for (int i = 0; i < cb_cmd_rows_count; i++) {
            if (cb_cmd_rows[i].type != CB_CMD_ROW_COMMAND) continue;
            const q2prox_cvar_info_t *e = cb_entries[cb_cmd_rows[i].data];
            if (e && e->name && !Q_stricmp(e->name, saved_name)) { cb_selected = i; break; }
        }
    }
    if (cb_selected < 0) {
        for (int i = 0; i < cb_cmd_rows_count; i++)
            if (cb_cmd_rows[i].type == CB_CMD_ROW_COMMAND) { cb_selected = i; break; }
    }
    if (cb_selected < 0 && cb_cmd_rows_count > 0) cb_selected = 0;

    cb_scroll = 0;
    cb_clear_selection();
}

static bool cb_faq_match_field(const char *s)
{
    if (CBQ_ContainsFAQ(s, cb_search_buf)) return true;
    for (int i = 0; i < cb_query.count; i++)
        if (CBQ_ContainsFAQ(s, cb_query.alternates[i])) return true;
    return false;
}

static bool cb_faq_matches(const cb_faq_t *faq)
{
    if (!cb_search_len) return true;
    for (int lang = 0; lang < 2; lang++) {
        const cb_faq_text_t *t = &faq->text[lang];
        if (cb_faq_match_field(t->question) || cb_faq_match_field(t->answer)) return true;
        for (const char *const *p = t->paragraphs; *p; p++)
            if (cb_faq_match_field(*p)) return true;
        for (const char *const *p = t->keywords; *p; p++)
            if (cb_faq_match_field(*p)) return true;
    }
    return false;
}

static void cb_rebuild_faq(void)
{
    cb_cmd_rows_count = cb_cmd_leaf_shown = 0;
    cb_cmd_leaf_total = q_countof(cb_faq_items);
    cb_selected = -1;
    for (int g = 0; !cb_menu_pick && g < q_countof(cb_faq_categories); g++) {
        bool header = false;
        for (int i = 0; i < q_countof(cb_faq_items); i++) {
            if (cb_faq_items[i].category != g || !cb_faq_matches(&cb_faq_items[i])) continue;
            cb_cmd_leaf_shown++;
            if (!header) {
                cb_cmd_emit_row(CB_CMD_PROV_FAQ, CB_CMD_ROW_GROUP, g);
                header = true;
            }
            if (!cb_search_len && cb_faq_collapsed[g]) continue;
            if (cb_selected < 0) cb_selected = cb_cmd_rows_count;
            cb_cmd_emit_row(CB_CMD_PROV_FAQ, CB_CMD_ROW_COMMAND, i);
        }
    }
    for (int i = 0; i < cb_cmd_rows_count; i++) cb_sorted[i] = i;
    cb_num_sorted = cb_cmd_rows_count;
    cb_prev_selected = -1;
    cb_scroll = 0;
    cb_clear_selection();
}

/* All: cvars, then FAQ above cb_entries_count; native and quick use negative IDs. */
static const char *cb_flat_name(int id)
{
    if (id >= cb_entries_count) return cb_faq_items[id-cb_entries_count].text[cb_lang_is_ru()].question;
    if (id >= 0) return cb_entries[id]->name;
    if (id & 1) return CBR_CommandAt((-1-id)/2)->name;
    const q2prox_quick_command_t *c = Q2PROX_QuickCommand_Get((-2-id)/2);
    return cb_lang_is_ru() ? c->ru_primary_utf8 : c->en_primary;
}

static int cb_flat_rank(int id)
{
    if (id >= cb_entries_count) return 2;
    const char *name = cb_flat_name(id);
    if (cb_search_prefix(name, cb_search_buf, cb_search_len)) return 0;
    return cb_search_contains(name, cb_search_buf) ? 1 : 3;
}

static int cb_cmp_all(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    if (x >= cb_entries_count && y >= cb_entries_count) return x - y;
    int rank = cb_flat_rank(x) - cb_flat_rank(y);
    return rank ? rank : Q_stricmp(cb_flat_name(x), cb_flat_name(y));
}

static void cb_rebuild_sorted_all(void)
{
    CBQ_Build(&cb_query, cb_search_buf);
    int count = 0;
    for (int i = 0; i < cb_entries_count; i++) {
        const q2prox_cvar_info_t *e = cb_entries[i];
        if (!cb_search_len || cb_search_contains(e->name, cb_search_buf)
            || cb_search_contains(e->desc, cb_search_buf)
            || cb_search_contains(e->values, cb_search_buf)
            || cb_search_contains(e->desc_ru, cb_search_buf)
            || cb_search_contains(e->values_ru, cb_search_buf)) cb_sorted[count++] = i;
    }
    for (int i = 0; i < CBR_CommandCount(); i++)
        if (cb_native_search_matches(CBR_CommandAt(i), cb_search_buf, cb_search_len))
            cb_sorted[count++] = -(2*i+1);
    for (int i = 0; i < Q2PROX_QuickCommand_Count(); i++)
        if (cb_cmd_search_matches(Q2PROX_QuickCommand_Get(i), cb_search_buf, cb_search_len))
            cb_sorted[count++] = -(2*i+2);
    if (cb_search_len && !cb_menu_pick)
        for (int i = 0; i < q_countof(cb_faq_items); i++)
            if (cb_faq_matches(&cb_faq_items[i])) cb_sorted[count++] = cb_entries_count + i;
    qsort(cb_sorted, count, sizeof(*cb_sorted), cb_cmp_all);
    cb_num_sorted = count;
    cb_selected = count ? 0 : -1;
    cb_scroll = 0;
    cb_clear_selection();
}

static void cb_rebuild_sorted(void)
{
    CBQ_Build(&cb_query, cb_search_buf);
    if (cb_view_kind == CB_VIEW_FAQ) { cb_rebuild_faq(); return; }
    if (cb_view_kind == CB_VIEW_ALL) { cb_rebuild_sorted_all(); return; }
    /* Q2PRO-X 2026-04-27: Commands tab uses a different index space
     * (quick_commands table). Branch early — no shared bucketing. */
    if (cb_in_commands_view()) {
        cb_rebuild_sorted_commands();
        return;
    }
    if (cb_in_debug_view()) {
        cb_rebuild_sorted_debug();
        return;
    }

    const int n = cb_entries_count;
    int prefix_cnt = 0;
    int other_cnt  = 0;
    int meta_cnt   = 0;
    int *buckets = Z_Malloc(3 * max(n, 1) * sizeof(int));
    int *prefix_bucket = buckets, *other_bucket = buckets+n, *meta_bucket = buckets+2*n;

    /* Q2PRO-X 2026-04-26: tab gate first.  For the All tab this is a
     * pass-all so behaviour matches v1 exactly when no search is
     * active.  Favorites and category tabs filter `cb_entries[]`
     * before the existing prefix-first / contains-fallback bucketing. */
    if (cb_search_len == 0) {
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!cb_entry_passes_tab(i, cb_view_kind)) continue;
            cb_sorted[k++] = i;
        }
        qsort(cb_sorted, k, sizeof(int), cb_cmp_entries);
        cb_num_sorted = k;
    } else {
        /* Q2PRO-X 2026-04-28 Phase 2: three-bucket rank for cvar tabs.
         *  1. prefix on name (best match: typing `cl_` shows cl_*)
         *  2. contains on name (substring inside the cvar id)
         *  3. metadata contains (UTF-8 case-fold) on EN desc/values
         *     AND RU desc_ru/values_ru — lets users type Cyrillic
         *     keywords like `громкость` and find any cvar whose RU
         *     description contains it. */
        for (int i = 0; i < n; i++) {
            if (!cb_entry_passes_tab(i, cb_view_kind)) continue;
            const q2prox_cvar_info_t *e = cb_entries[i];
            const char *name = e->name;
            if (cb_search_prefix(name, cb_search_buf, cb_search_len)) {
                prefix_bucket[prefix_cnt++] = i;
            } else if (cb_search_contains(name, cb_search_buf)) {
                other_bucket[other_cnt++] = i;
            } else if (cb_search_contains(e->desc,      cb_search_buf)
                    || cb_search_contains(e->values,    cb_search_buf)
                    || cb_search_contains(e->desc_ru,   cb_search_buf)
                    || cb_search_contains(e->values_ru, cb_search_buf)) {
                meta_bucket[meta_cnt++] = i;
            }
        }
        qsort(prefix_bucket, prefix_cnt, sizeof(int), cb_cmp_entries);
        qsort(other_bucket,  other_cnt,  sizeof(int), cb_cmp_entries);
        qsort(meta_bucket,   meta_cnt,   sizeof(int), cb_cmp_entries);

        int k = 0;
        for (int i = 0; i < prefix_cnt; i++) cb_sorted[k++] = prefix_bucket[i];
        for (int i = 0; i < other_cnt;  i++) cb_sorted[k++] = other_bucket[i];
        for (int i = 0; i < meta_cnt;   i++) cb_sorted[k++] = meta_bucket[i];
        cb_num_sorted = k;
    }

    Z_Free(buckets);

    /* Pin selection to first row of filtered list so the detail pane
     * reflects the best match while the user is typing. */
    cb_selected = (cb_num_sorted > 0) ? 0 : -1;
    cb_scroll = 0;
    cb_clear_selection();
}

/* Capture the currently-selected cvar name (if any), so a tab switch
 * can restore selection by name even though the index space changes
 * across the rebuild. */
static const char *cb_selected_cvar_name(void)
{
    if (cb_selected < 0 || cb_selected >= cb_num_sorted) return NULL;
    const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
    return e ? e->name : NULL;
}

static void cb_restore_selection_by_name(const char *name)
{
    if (!name || !*name || cb_num_sorted <= 0) return;
    for (int i = 0; i < cb_num_sorted; i++) {
        const q2prox_cvar_info_t *e = cb_entry_at(i);
        if (e && e->name && !Q_stricmp(e->name, name)) {
            cb_selected = i;
            return;
        }
    }
}

static void cb_set_view(cb_view_kind_t k)
{
    if ((int)k < 0 || (int)k >= CB_VIEW_COUNT) return;
    if (k == cb_view_kind) return;
    char saved_name[128] = "";
    const char *cur = cb_selected_cvar_name();
    if (cur) Q_strlcpy(saved_name, cur, sizeof(saved_name));
    cb_view_kind = k;
    if (cb_last_tab_cvar && !cb_menu_pick)
        Cvar_Set("cl_cvar_browser_last_tab", cb_view_name(k));
    cb_rebuild_sorted();
    cb_restore_selection_by_name(saved_name);
}

/* ========================================================================= */
/*  Layout                                                                   */
/* ========================================================================= */

static void cb_get_hud_mouse(int *hx, int *hy)
{
    /* window-pixel → content-local → HUD-space, same flow as modhelp
     * (see mh_get_hud_mouse). Keeps hover / click math accurate inside
     * an aspect-preserved content rect. */
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    int cx, cy;
    SCR_WindowToContent(cb_mouse_px, cb_mouse_py, &cx, &cy);
    if (cb_hud_scale_w > 0 && cw > 0) {
        *hx = cx * cb_hud_scale_w / cw;
        *hy = cy * cb_hud_scale_h / ch;
    } else {
        *hx = cx;
        *hy = cy;
    }
}

static void cb_compute_layout(int hud_w, int hud_h)
{
    cb_update_metrics();

    cb_hud_w = hud_w;
    cb_hud_h = hud_h;
    cb_hud_scale_w = hud_w;
    cb_hud_scale_h = hud_h;

    /* Fullscreen mode covers the entire HUD; user position/size
     * cvars stay as-is so toggling fullscreen off restores the
     * previous geometry. */
    if (cb_fullscreen_on()) {
        cb_win_w = hud_w;
        cb_win_h = hud_h;
        cb_win_x = 0;
        cb_win_y = 0;
    } else {
        /* Choose window size: either user-resized (sticky after first drag)
         * or the default 86% centred layout. Both sizes are clamped to min
         * usable bounds and to the HUD extents so resize cannot produce an
         * unusable or off-screen window. */
        int w, h;
        if (cb_user_w > 0 && cb_user_h > 0) {
            w = cb_user_w;
            h = cb_user_h;
        } else {
            w = (hud_w * 86) / 100;
            h = (hud_h * 86) / 100;
            if (w < 480) w = min(hud_w - 40, 480);
            if (h < 320) h = min(hud_h - 40, 320);
        }
        if (w < CB_MIN_W) w = CB_MIN_W;
        if (h < CB_MIN_H) h = CB_MIN_H;
        if (w > hud_w)    w = hud_w;
        if (h > hud_h)    h = hud_h;
        cb_win_w = w;
        cb_win_h = h;

        /* Position: user-moved (sticky after first drag) or default centred. */
        if (cb_user_x != CB_POS_DEFAULT && cb_user_y != CB_POS_DEFAULT) {
            cb_win_x = cb_user_x;
            cb_win_y = cb_user_y;
        } else {
            cb_win_x = (hud_w - cb_win_w) / 2;
            cb_win_y = (hud_h - cb_win_h) / 2;
        }
        /* Clamp so the window stays fully on-screen after resize or HUD change. */
        if (cb_win_x < 0)                    cb_win_x = 0;
        if (cb_win_y < 0)                    cb_win_y = 0;
        if (cb_win_x + cb_win_w > hud_w)    cb_win_x = hud_w - cb_win_w;
        if (cb_win_y + cb_win_h > hud_h)    cb_win_y = hud_h - cb_win_h;
    }

    /* Close button in top-right. */
    cb_close_w = max(cb_button_width_for_glyphs(1), CB_FONT_W * 3);
    cb_close_h = CB_HEADER_H - 2;
    cb_close_x = cb_win_x + cb_win_w - cb_close_w - 2;
    cb_close_y = cb_win_y + 1;

    /* Fullscreen toggle [F] just to the left of close. */
    cb_fs_w = max(cb_button_width_for_glyphs(1), CB_FONT_W * 3);
    cb_fs_h = CB_HEADER_H - 2;
    cb_fs_x = cb_close_x - cb_fs_w - 2;
    cb_fs_y = cb_win_y + 1;

    /* Settings button [gear] just to the left of the fullscreen button. */
    cb_cfg_w = max(cb_button_width_for_glyphs(1), CB_FONT_W * 3);
    cb_cfg_h = CB_HEADER_H - 2;
    cb_cfg_x = cb_fs_x - cb_cfg_w - 2;
    cb_cfg_y = cb_win_y + 1;

    /* En / Ru language buttons just to the left of the close button. */
    cb_lang_ru_w = max(cb_button_width_for_glyphs(2), CB_FONT_W * 3);
    cb_lang_ru_h = CB_HEADER_H - 2;
    cb_lang_ru_x = cb_cfg_x - cb_lang_ru_w - 2;
    cb_lang_ru_y = cb_win_y + 1;
    cb_lang_en_w = max(cb_button_width_for_glyphs(2), CB_FONT_W * 3);
    cb_lang_en_h = CB_HEADER_H - 2;
    cb_lang_en_x = cb_lang_ru_x - cb_lang_en_w - 2;
    cb_lang_en_y = cb_win_y + 1;

    /* Copy button to the left of the En/Ru pair. Prefer the full label
     * width for the current language, but cap the button so it cannot
     * starve the header title on narrow windows. The label draw path then
     * chooses between full text and compact single-letter fallback. */
    {
        int copy_full_glyphs = cb_glyph_count(cb_L_copy());
        int copy_min_w = max(cb_button_width_for_glyphs(1), CB_FONT_W * 3);
        int copy_full_w = cb_button_width_for_glyphs(copy_full_glyphs);
        int copy_cap_w = max(copy_min_w, cb_win_w / 4);
        cb_copy_w = min(copy_full_w, copy_cap_w);
    }
    cb_copy_h = CB_HEADER_H - 2;
    cb_copy_x = cb_lang_en_x - cb_copy_w - 4;
    cb_copy_y = cb_win_y + 1;

    /* Search field row directly below header. */
    cb_search_y = cb_win_y + CB_HEADER_H + CB_PAD;

    /* Search clear button — 3-glyph wide at the right end of the
     * search field row; only shown when the search buffer is non-empty. */
    cb_srch_clr_w = CB_FONT_W * 3;
    cb_srch_clr_h = CB_SEARCH_H;
    cb_srch_clr_y = cb_search_y;
    /* x is computed after cb_list_x/w are known (below). */

    /* ----- Tab strip layout (Q2PRO-X 2026-04-26) ----- */
    /* Sits between the search row and the body panes.  Pick full
     * labels first; if total width overflows the window even with a
     * one-row layout, switch to short labels.  If short labels still
     * overflow one row, wrap to two rows so every tab stays visible
     * and clickable.  Hidden overflow menus would require more chrome
     * for less discoverability. */
    {
        int tab_strip_top = cb_search_y + CB_SEARCH_H + CB_PAD;
        int tab_strip_x   = cb_win_x + CB_PAD;
        int tab_strip_max = cb_win_w - 2 * CB_PAD;
        int row_h         = CB_FONT_H + 6;

        /* Compute widths for both label modes. */
        int wfull[CB_VIEW_COUNT], wshort[CB_VIEW_COUNT];
        int total_full = 0, total_short = 0;
        for (int k = 0; k < CB_VIEW_COUNT; k++) {
            int gf = cb_glyph_count(cb_view_label((cb_view_kind_t)k, false));
            int gs = cb_glyph_count(cb_view_label((cb_view_kind_t)k, true));
            wfull[k]  = gf * CB_FONT_W + 2 * CB_TAB_PAD_X;
            wshort[k] = gs * CB_FONT_W + 2 * CB_TAB_PAD_X;
            total_full  += wfull[k]  + (k > 0 ? CB_TAB_GAP : 0);
            total_short += wshort[k] + (k > 0 ? CB_TAB_GAP : 0);
        }

        bool short_form = (total_full > tab_strip_max);
        cb_tab_short_labels = short_form;
        const int *w = short_form ? wshort : wfull;
        int total = short_form ? total_short : total_full;

        /* Will it fit on one row?  If not, wrap to two. */
        bool one_row = (total <= tab_strip_max);
        if (one_row) {
            int x = tab_strip_x;
            for (int k = 0; k < CB_VIEW_COUNT; k++) {
                cb_tab_x[k] = x;
                cb_tab_y[k] = tab_strip_top;
                cb_tab_w[k] = w[k];
                cb_tab_h[k] = row_h;
                x += w[k] + CB_TAB_GAP;
            }
            cb_tab_strip_h = row_h;
        } else {
            /* Greedy two-row pack: place tabs left-to-right; when
             * the next one wouldn't fit on the current row, wrap.
             * Prefer the second row to be roughly balanced — accept
             * the simple greedy result for now (acceptable per TZ). */
            int x = tab_strip_x;
            int y = tab_strip_top;
            int row_idx = 0;
            for (int k = 0; k < CB_VIEW_COUNT; k++) {
                if (x + w[k] > tab_strip_x + tab_strip_max && row_idx == 0) {
                    /* wrap */
                    row_idx = 1;
                    x = tab_strip_x;
                    y = tab_strip_top + row_h + 2;
                }
                cb_tab_x[k] = x;
                cb_tab_y[k] = y;
                cb_tab_w[k] = w[k];
                cb_tab_h[k] = row_h;
                x += w[k] + CB_TAB_GAP;
            }
            cb_tab_strip_h = (row_idx == 0) ? row_h : (row_h * 2 + 2);
        }
    }

    /* Two-pane split — 55% list, 45% detail.  body_y now sits below
     * the tab strip so panes never overlap tab cells. */
    int body_y = cb_search_y + CB_SEARCH_H + CB_PAD + cb_tab_strip_h + CB_PAD;
    int body_h = cb_win_y + cb_win_h - body_y - CB_PAD;
    int body_x = cb_win_x + CB_PAD;
    int body_w = cb_win_w - 2 * CB_PAD;

    cb_list_x = body_x;
    cb_list_y = body_y;
    /* Splitter override or default 55%.  Clamp so neither pane
     * collapses below 8 chars wide. */
    int list_w_min = min(CB_FONT_W * 8, (body_w-CB_PAD)/2);
    int list_w_max = body_w - CB_PAD - list_w_min;
    if (list_w_max < list_w_min) list_w_max = list_w_min;
    if (cb_list_w_override > 0) {
        cb_list_w = cb_list_w_override;
    } else {
        cb_list_w = (body_w * 55) / 100;
    }
    if (cb_list_w < list_w_min) cb_list_w = list_w_min;
    if (cb_list_w > list_w_max) cb_list_w = list_w_max;
    cb_list_h = body_h;
    cb_srch_clr_x = cb_list_x + cb_list_w - cb_srch_clr_w;

    cb_detail_x = cb_list_x + cb_list_w + CB_PAD;
    cb_detail_y = body_y;
    cb_detail_w = body_w - cb_list_w - CB_PAD;

    cb_visible_rows = cb_list_h / CB_ROW_H;
    if (cb_visible_rows < 1) cb_visible_rows = 1;

    /* Inner-list NAME | VALUE split.  Default value column ≈ 35 %
     * of the list pane.  Both halves clamped to a minimum so neither
     * collapses past readability. */
    int inner_min = CB_FONT_W * 6;
    int inner_max = cb_list_w - inner_min - CB_PAD;
    if (inner_max < inner_min) inner_max = inner_min;
    int value_w = (cb_list_value_w_override > 0)
                ? cb_list_value_w_override
                : (cb_list_w * 35) / 100;
    if (value_w < inner_min) value_w = inner_min;
    if (value_w > inner_max) value_w = inner_max;
    /* 2026-04-26: reserve a CB_SCROLLBAR_W lane on the right of the
     * list for the row scrollbar — matches server browser layout.
     * Lane is always reserved so column widths don't twitch when the
     * list crosses the visible-rows threshold. */
    int inner_w = cb_list_w - CB_SCROLLBAR_W;
    if (inner_w < CB_SCROLLBAR_W) inner_w = cb_list_w;   /* tiny window: skip */
    cb_list_value_w = value_w;
    cb_list_name_w  = inner_w - value_w - CB_PAD;
    cb_list_value_x = cb_list_x + cb_list_name_w + CB_PAD;

    /* Bottom-right resize grip — inset 2 px from the window border
     * so the dot pattern doesn't visually overlap the frame line. */
    cb_grip_x = cb_win_x + cb_win_w - CB_GRIP_SIZE - 2;
    cb_grip_y = cb_win_y + cb_win_h - CB_GRIP_SIZE - 2;
}

/* ========================================================================= */
/*  Language helpers                                                         */
/* ========================================================================= */

static bool cb_lang_is_ru(void)
{
    // Unified with the Q2PRO-X Russian display-localization baseline:
    // Russian mode -> Russian-facing browser labels / metadata; English
    // mode -> English-facing. Previously the browser had its own
    // independent cl_cvar_browser_lang cvar, which could leave the
    // browser stuck in RU while the rest of the UI switched to EN.
    // The legacy cvar is still registered (so user configs referencing
    // it don't error) but no longer read here.
    return CL_RussianDisplayEnabled();
}

/* Pick the bilingual field; fall back to the English field when the
 * Russian entry is still NULL (unmigrated). Safe against NULL entries. */
static const char *cb_desc_text(const q2prox_cvar_info_t *e)
{
    if (!e) return "";
    if (cb_lang_is_ru() && e->desc_ru && *e->desc_ru)
        return e->desc_ru;
    return e->desc ? e->desc : "";
}

static const char *cb_values_text(const q2prox_cvar_info_t *e)
{
    if (!e) return "";
    if (cb_lang_is_ru() && e->values_ru && *e->values_ru)
        return e->values_ru;
    return e->values ? e->values : "";
}

/* Forward declarations for cb_copy_selected, which references helpers
 * defined further down. */
static const char *cb_cvar_value_str(const char *name);
static bool        cb_lang_is_ru(void);
static const char *cb_desc_text(const q2prox_cvar_info_t *e);
static const char *cb_values_text(const q2prox_cvar_info_t *e);

/* Clear all detail-pane text selection state. Called on cvar change,
 * filter rebuild, language switch, resize, move drag, and browser close. */
static void cb_clear_selection(void)
{
    cb_sel_active    = false;
    cb_sel_has       = false;
    cb_sel_anc_frag  = 0;
    cb_sel_anc_glyph = 0;
    cb_sel_foc_frag  = 0;
    cb_sel_foc_glyph = 0;
}

/* Map a HUD-space point to the nearest text fragment and glyph offset.
 * Only considers fragments that are within the visible detail pane bounds.
 * Returns false if no fragments are captured or none are visible. */
static bool cb_hit_frag(int mx, int my, int *out_frag, int *out_glyph)
{
    if (cb_frag_count == 0)
        return false;

    /* Find the row (by y) that is closest to my, among visible fragments. */
    int best_frag = -1;
    int best_dist = INT_MAX;
    for (int i = 0; i < cb_frag_count; i++) {
        int fy     = cb_frags[i].y;
        int fy_bot = fy + CB_ROW_H;
        /* Skip fragments scrolled fully outside the visible pane. */
        if (fy_bot <= cb_detail_y || fy >= cb_detail_y + cb_detail_pane_h)
            continue;
        int dy = (my < fy) ? (fy - my) : (my >= fy_bot ? my - fy_bot + 1 : 0);
        if (dy < best_dist) {
            best_dist = dy;
            best_frag = i;
        }
    }
    if (best_frag < 0)
        return false;

    /* Among all visible fragments sharing the same y row, pick the one
     * whose x range is closest to mx. */
    int row_y        = cb_frags[best_frag].y;
    int best_x_dist  = INT_MAX;
    int best_row_frag = best_frag;
    for (int i = 0; i < cb_frag_count; i++) {
        if (cb_frags[i].y != row_y)
            continue;
        int fx       = cb_frags[i].x;
        int fx_right = fx + cb_frags[i].glyph_count * CB_ADVANCE_W;
        int dx = (mx < fx) ? (fx - mx) : (mx >= fx_right ? mx - fx_right + 1 : 0);
        if (dx < best_x_dist) {
            best_x_dist   = dx;
            best_row_frag = i;
        }
    }

    *out_frag = best_row_frag;
    const cb_frag_t *f = &cb_frags[best_row_frag];
    int g = (mx - f->x) / CB_ADVANCE_W;
    if (g < 0)             g = 0;
    if (g > f->glyph_count) g = f->glyph_count;
    *out_glyph = g;
    return true;
}

/* Draw semi-transparent highlight rectangles for the current selection.
 * Must be called inside the detail-pane clip rect. */
static void cb_draw_selection_highlights(void)
{
    if ((!cb_sel_has && !cb_sel_active) || cb_frag_count == 0)
        return;

    /* Normalise to display order (anchor <= focus). */
    int a_frag, a_glyph, f_frag, f_glyph;
    bool ordered = (cb_sel_anc_frag < cb_sel_foc_frag)
                || (cb_sel_anc_frag == cb_sel_foc_frag
                    && cb_sel_anc_glyph <= cb_sel_foc_glyph);
    if (ordered) {
        a_frag = cb_sel_anc_frag;  a_glyph = cb_sel_anc_glyph;
        f_frag = cb_sel_foc_frag;  f_glyph = cb_sel_foc_glyph;
    } else {
        a_frag = cb_sel_foc_frag;  a_glyph = cb_sel_foc_glyph;
        f_frag = cb_sel_anc_frag;  f_glyph = cb_sel_anc_glyph;
    }
    if (a_frag == f_frag && a_glyph == f_glyph)
        return;

    uint32_t hl = MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(50, 110, 200, 110));
    for (int i = a_frag; i <= f_frag && i < cb_frag_count; i++) {
        const cb_frag_t *fr = &cb_frags[i];
        int g_start = (i == a_frag) ? a_glyph : 0;
        int g_end   = (i == f_frag) ? f_glyph : fr->glyph_count;
        if (g_start >= g_end)
            continue;
        int hx = fr->x + g_start * CB_ADVANCE_W;
        int hw = (g_end - g_start) * CB_ADVANCE_W;
        R_DrawFill32(hx, fr->y, hw, CB_ROW_H, hl);
    }
}

/* Reconstruct the selected substring from the fragment table and copy it
 * to the clipboard. Inserts a space between fragments on different rows. */
static void (*cb_capture_clipboard)(const char *text);

static void cb_set_clipboard(const char *text)
{
    if (cb_capture_clipboard) cb_capture_clipboard(text);
    else if (vid && vid->set_clipboard_data) vid->set_clipboard_data(text);
}

static void cb_copy_selection_text(void)
{
    if (!cb_sel_has || cb_frag_count == 0)
        return;
    if (!vid || !vid->set_clipboard_data)
        return;

    int a_frag, a_glyph, f_frag, f_glyph;
    bool ordered = (cb_sel_anc_frag < cb_sel_foc_frag)
                || (cb_sel_anc_frag == cb_sel_foc_frag
                    && cb_sel_anc_glyph <= cb_sel_foc_glyph);
    if (ordered) {
        a_frag = cb_sel_anc_frag;  a_glyph = cb_sel_anc_glyph;
        f_frag = cb_sel_foc_frag;  f_glyph = cb_sel_foc_glyph;
    } else {
        a_frag = cb_sel_foc_frag;  a_glyph = cb_sel_foc_glyph;
        f_frag = cb_sel_anc_frag;  f_glyph = cb_sel_anc_glyph;
    }
    if (a_frag == f_frag && a_glyph == f_glyph)
        return;

    char buf[4096];
    int  buf_len = 0;
    int  prev_y  = -1;

    for (int i = a_frag; i <= f_frag && i < cb_frag_count; i++) {
        const cb_frag_t *fr = &cb_frags[i];
        int g_start = (i == a_frag) ? a_glyph : 0;
        int g_end   = (i == f_frag) ? f_glyph : fr->glyph_count;
        if (g_start >= g_end)
            continue;

        if (prev_y >= 0 && fr->y != prev_y && buf_len < (int)sizeof(buf) - 1)
            buf[buf_len++] = ' ';
        prev_y = fr->y;

        /* Walk UTF-8 codepoints: skip g_start, then copy g_end-g_start. */
        const char *p = fr->text;
        int g = 0;
        while (*p && g < g_start) {
            if ((uint8_t)*p < 0x80) p++;
            else (void)UTF8_ReadCodePoint(&p);
            g++;
        }
        int remaining = g_end - g_start;
        while (*p && remaining > 0 && buf_len < (int)sizeof(buf) - 4) {
            const char *prev_p = p;
            if ((uint8_t)*p < 0x80) p++;
            else (void)UTF8_ReadCodePoint(&p);
            int nb = (int)(p - prev_p);
            if (buf_len + nb < (int)sizeof(buf)) {
                memcpy(buf + buf_len, prev_p, nb);
                buf_len += nb;
            }
            remaining--;
        }
    }

    buf[buf_len] = '\0';
    if (buf_len > 0)
        cb_set_clipboard(buf);
}

/* Copy the full description of the currently selected cvar to the
 * system clipboard, using the authoritative source text of the current
 * language (Russian if available in Ru mode, otherwise English). The
 * Unicode bytes are passed straight through to `vid->set_clipboard_data`
 * — Windows CF_UNICODETEXT path was upgraded in the same pass. */
static void cb_copy_selected(void)
{
    if (cb_selected < 0 || cb_selected >= cb_num_sorted)
        return;
    if (!vid || !vid->set_clipboard_data)
        return;

    char buf[4096];
    const cb_faq_t *faq = cb_faq_at(cb_selected);
    if (faq) {
        const cb_faq_text_t *t = &faq->text[cb_lang_is_ru()];
        Q_snprintf(buf, sizeof(buf), "%s\n\n%s", t->question, t->answer);
        for (const char *const *p = t->paragraphs; *p; p++) {
            Q_strlcat(buf, "\n\n", sizeof(buf));
            Q_strlcat(buf, *p, sizeof(buf));
        }
    } else if (cb_native_at(cb_selected)) {
        const q2px_cmdcat_entry_t *n = cb_native_at(cb_selected);
        Q_snprintf(buf, sizeof(buf), "%s\n%s\n%s\n%s\n", n->name,
            cb_lang_is_ru() ? n->ru_title : n->en_title,
            cb_lang_is_ru() ? n->ru_desc : n->en_desc, n->syntax);
    } else if (cb_command_at(cb_selected)) {
        const q2prox_quick_command_t *c = cb_command_at(cb_selected);
        if (!c) return;
        bool ru = cb_lang_is_ru();
        Q_snprintf(buf, sizeof(buf), "%s\n%s\n%s\n",
                   ru ? c->ru_primary_utf8 : c->en_primary,
                   ru ? c->ru_title_utf8   : c->en_title,
                   ru ? c->ru_desc_utf8    : c->en_desc);
    } else {
        const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
        if (!e || !e->name) return;
        /* Build a multi-line blob: name, current value, description,
         * values — matches what the detail pane shows. */
        Q_snprintf(buf, sizeof(buf),
                   "%s\ncurrent value: %s\ndescription: %s\nvalues: %s\n",
                   e->name, cb_cvar_value_str(e->name),
                   cb_desc_text(e), cb_values_text(e));
    }
    cb_set_clipboard(buf);
    cb_copy_flash_time = cls.realtime;
}

static const char *cb_L_copy(void)  { return cb_lang_is_ru() ? "Копировать" : "Copy"; }
static const char *cb_L_copied(void){ return cb_lang_is_ru() ? "Описание скопировано" : "Copied description"; }
static const char *cb_L_copy_compact(void){ return cb_lang_is_ru() ? "К" : "C"; }
static const char *cb_L_title(void){ return cb_lang_is_ru() ? "Q2PRO-X  Справочник cvar" : "Q2PRO-X  Cvar Reference"; }
static const char *cb_L_hint_tab(void){ return cb_lang_is_ru() ? "[Tab] автодополнить" : "[Tab] complete"; }
static const char *cb_L_hint_esc(void){ return cb_lang_is_ru() ? "[Esc] закрыть" : "[Esc] close"; }

/* Browser chrome labels — per MD/cvar_browser_ru_translation_master.md §3.
 * Stored as UTF-8; rendered through the browser-local unified EN+RU atlas. */
static const char *cb_L_search(void)            { return cb_lang_is_ru() ? "поиск:"        : "Find:"; }
static const char *cb_L_description(void)       { return cb_lang_is_ru() ? "описание:"      : "description:"; }
static const char *cb_L_values(void)            { return cb_lang_is_ru() ? "значения:"      : "values:"; }
static const char *cb_L_current_value(void)     { return cb_lang_is_ru() ? "текущее значение:" : "current value:"; }
static const char *cb_L_no_matches(void)        { return cb_lang_is_ru() ? "(ничего не найдено)" : "(no matches)"; }
static const char *cb_L_nothing_selected(void)  { return cb_lang_is_ru() ? "(ничего не выбрано)" : "(nothing selected)"; }
static const char *cb_L_type_to_filter(void)    { return cb_lang_is_ru() ? "(введите фильтр)"    : "(type to filter)"; }
static const char *cb_L_no_description(void)    { return cb_lang_is_ru() ? "(нет описания)"      : "(no description)"; }

/* ========================================================================= */
/*  Text helpers                                                             */
/* ========================================================================= */

static const char *cb_cvar_value_str(const char *name)
{
    cvar_t *v = Cvar_FindVar(name);
    return v ? v->string
             : (cb_lang_is_ru() ? "(не зарегистрирован)" : "(not registered)");
}

static const char *cb_source_label(q2prox_cvar_source_t s)
{
    switch (s) {
    case Q2PROX_CVAR_Q2PRO:        return "Q2PRO";
    case Q2PROX_CVAR_Q2PRO_SERVER: return "Q2PRO-server";
    case Q2PROX_CVAR_Q2PRO_BOTH:   return "Q2PRO-client/server";
    case Q2PROX_CVAR_Q2PROX:       return "Q2PRO-X";
    case Q2PROX_CVAR_RUNTIME:      return "Runtime";
    }
    return "?";
}

static uint32_t cb_source_color(q2prox_cvar_source_t s, uint8_t a)
{
    switch (s) {
    case Q2PROX_CVAR_Q2PRO:        return MakeColor(220, 220,  80, a);  /* yellow  */
    case Q2PROX_CVAR_Q2PRO_SERVER: return MakeColor(230,  80,  80, a);  /* red     */
    case Q2PROX_CVAR_Q2PRO_BOTH:   return MakeColor( 90, 150, 230, a);  /* blue    */
    case Q2PROX_CVAR_Q2PROX:       return MakeColor(200,  80, 220, a);  /* magenta */
    case Q2PROX_CVAR_RUNTIME:      return MakeColor(200, 200, 200, a);
    }
    return MakeColor(200, 200, 200, a);
}

/* ========================================================================= */
/*  Drawing                                                                  */
/* ========================================================================= */

/* Convert a Unicode codepoint to the CP1251 byte position in the unified
 * browser font atlas. Covers every CP1251 codepoint the browser actually
 * emits (Cyrillic + common Russian typographic punctuation) — em dash,
 * en dash, section sign, curly quotes, guillemets, ellipsis, bullet, NBSP,
 * degree, plus-minus, №. Returns 0 for unsupported codepoints so the
 * caller can log once and substitute '?'. */
static int cb_cp_to_cp1251(uint32_t cp)
{
    /* Cyrillic main block + Ё/ё */
    if (cp == 0x0401) return 0xA8;                                  /* Ё */
    if (cp == 0x0451) return 0xB8;                                  /* ё */
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);  /* А..Я */
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);  /* а..я */

    /* CP1251 high-half — punctuation and symbols actually used in Russian
     * strings across the browser and metadata tables. Every byte here has
     * a matching glyph cell in q2prox_cvar_font.png (see tools/gen_cvar_font.py). */
    switch (cp) {
    case 0x2014: return 0x97;   /* — em dash (most common offender in `?` bug) */
    case 0x2013: return 0x96;   /* – en dash */
    case 0x00A7: return 0xA7;   /* § section sign */
    case 0x2026: return 0x85;   /* … horizontal ellipsis */
    case 0x2018: return 0x91;   /* ' left single quote */
    case 0x2019: return 0x92;   /* ' right single quote / apostrophe */
    case 0x201C: return 0x93;   /* " left double quote */
    case 0x201D: return 0x94;   /* " right double quote */
    case 0x201A: return 0x82;   /* ‚ single low-9 quote */
    case 0x201E: return 0x84;   /* „ double low-9 quote */
    case 0x00AB: return 0xAB;   /* « left guillemet */
    case 0x00BB: return 0xBB;   /* » right guillemet */
    case 0x2022: return 0x95;   /* • bullet */
    case 0x2020: return 0x86;   /* † dagger */
    case 0x2021: return 0x87;   /* ‡ double dagger */
    case 0x00A0: return 0xA0;   /* nbsp */
    case 0x00A9: return 0xA9;   /* © */
    case 0x00AE: return 0xAE;   /* ® */
    case 0x00B0: return 0xB0;   /* ° */
    case 0x00B1: return 0xB1;   /* ± */
    case 0x00B5: return 0xB5;   /* µ */
    case 0x00B6: return 0xB6;   /* ¶ */
    case 0x00B7: return 0xB7;   /* · middle dot */
    case 0x2116: return 0xB9;   /* № numero sign */
    case 0x2030: return 0x89;   /* ‰ per mille */
    case 0x2039: return 0x8B;   /* ‹ */
    case 0x203A: return 0x9B;   /* › */
    case 0x20AC: return 0x88;   /* € */
    case 0x2122: return 0x99;   /* ™ */
    case 0x00A4: return 0xA4;   /* ¤ */
    case 0x00A6: return 0xA6;   /* ¦ */
    case 0x00AC: return 0xAC;   /* ¬ */
    case 0x00AD: return 0xAD;   /* soft hyphen */
    }
    return 0;
}

/* Missing-glyph diagnostic: remembers codepoints we've already warned about
 * and emits a single Com_DPrintf per unique cp the first time it hits the
 * fallback. Per round-3 acceptance: ? must appear only where the source
 * string actually contains '?', and a missing glyph must leave a developer
 * trace so it's fixable rather than silently swallowed. */
#define CB_MISSING_CAP 64
static uint32_t cb_missing_seen[CB_MISSING_CAP];
static int      cb_missing_count;

static void cb_report_missing(uint32_t cp)
{
    for (int i = 0; i < cb_missing_count; i++)
        if (cb_missing_seen[i] == cp)
            return;
    if (cb_missing_count < CB_MISSING_CAP)
        cb_missing_seen[cb_missing_count++] = cp;
    Com_DPrintf("cvar_browser: missing glyph for U+%04X (rendered as '?')\n",
                (unsigned)cp);
}

/* Called after every vid_restart so the stale pre-restart handle is cleared.
 * Without this, cb_font_tried stays true and cb_font_pic holds a handle that
 * no longer maps to any live image in the freshly rebuilt renderer, causing
 * an IMG_ForHandle assertion on the next draw call. */
void CB_RegisterMedia(void)
{
    cb_font_tried = false;
    cb_font_pic   = 0;
}

/* Lazily register the unified browser font atlas on first use. `cb_font_tried`
 * is a sticky flag so repeated failures don't re-hit the filesystem. */
static void cb_ensure_font(void)
{
    if (cb_font_tried)
        return;
    cb_font_tried = true;
    cb_font_pic = R_RegisterFont("q2prox_cvar_font");
}

/* Draw a UTF-8 string clipped to `max_chars` glyph cells, advancing by
 * CB_FONT_W per cell. Both ASCII and Cyrillic render from the single
 * browser-local atlas via R_DrawCharStretch, so mixed-script lines share
 * one visual language (weight, baseline, cell pitch).
 *
 * Emergency fallback (atlas missing): transliterate to Latin and render
 * via the stock 8x8 conchars inside the CB_FONT_W cell. Text stays
 * readable, never the primary path. `font` is the stock conchars handle
 * held for exactly this fallback.
 *
 * Draw-colour state (R_SetColor / R_SetAlpha) is configured by the caller. */
static int cb_draw_string(int x, int y, int max_chars, const char *s, int font)
{
    if (!s || !*s || max_chars <= 0)
        return x;

    /* Measure-only pass: return the advanced x without emitting any draw
     * calls, so cb_draw_wrapped / _sentences / _enum can compute the total
     * laid-out height of the detail content before we actually render it
     * with a clip rect + scroll offset. */
    if (cb_measure_mode) {
        int n = 0;
        const char *p = s;
        while (*p && n < max_chars) {
            if ((uint8_t)*p < 0x80) {
                p++;
            } else {
                (void)UTF8_ReadCodePoint(&p);
            }
            n++;
        }
        return x + n * CB_ADVANCE_W;
    }

    /* Fragment capture for detail-pane text selection. Recorded before any
     * rendering so the stored text always matches the original UTF-8, even
     * when the emergency translit path is taken below. */
    if (cb_frag_capture && cb_frag_count < CB_MAX_FRAGS) {
        cb_frag_t *frag = &cb_frags[cb_frag_count];
        frag->x = x;
        frag->y = y;
        const char *pp = s;
        int gc = 0, bc = 0;
        while (*pp && gc < max_chars && bc < CB_FRAG_TEXT_MAX - 1) {
            const char *prev = pp;
            if ((uint8_t)*pp < 0x80) pp++;
            else (void)UTF8_ReadCodePoint(&pp);
            int nb = (int)(pp - prev);
            if (bc + nb >= CB_FRAG_TEXT_MAX)
                break;
            memcpy(frag->text + bc, prev, nb);
            bc += nb;
            gc++;
        }
        frag->text[bc] = '\0';
        frag->glyph_count = gc;
        cb_frag_count++;
    }

    cb_ensure_font();
    bool modern = IFaceFont_BrowserEnabled();

    if (!cb_font_pic && !modern) {
        /* Emergency path — atlas missing. Translit to ASCII so the
         * content remains readable; render glyphs from stock conchars
         * at CB_FONT_W pitch. Cells look sparse but never garbled. */
        char buf[1024];
        UTF8_TranslitBuffer(buf, s, sizeof(buf));
        const char *p = buf;
        int drawn = 0;
        while (*p && drawn < max_chars) {
            R_DrawChar(x, y, 0, (uint8_t)*p, font);
            x += CB_ADVANCE_W;
            p++;
            drawn++;
        }
        return x;
    }

    const char *p = s;
    int drawn = 0;
    while (*p && drawn < max_chars) {
        uint8_t c0 = (uint8_t)*p;
        int cell;
        if (c0 < 0x80) {
            cell = c0;
            p++;
        } else {
            uint32_t cp = UTF8_ReadCodePoint(&p);
            cell = cb_cp_to_cp1251(cp);
            if (!cell) {
                cb_report_missing(cp);
                cell = '?';
            }
        }
        /* Q2PRO-X 2026-04-26: when cl_browser_font_mode=1, render through
         * the Iskra atlas at the same 12x16 cell stride; selection
         * fragments / cb_glyph_count() / cb_copy_selection_text() all
         * stay cell-indexed so the copy contracts and tabs/favorites
         * row math don't move. */
        if (modern) {
            IFaceFont_DrawByteSized(x, y, cell, CB_FONT_W, CB_FONT_H, font);
        } else {
            R_DrawCharStretch(x, y, CB_FONT_W, CB_FONT_H, 0, cell, cb_font_pic);
        }
        /* Texture rendered at CB_FONT_W wide, but step by CB_ADVANCE_W
         * so adjacent Iskra glyphs share their built-in padding columns
         * (same trick demo_browser uses). */
        x += CB_ADVANCE_W;
        drawn++;
    }
    return x;
}

/* Measure a UTF-8 string in glyph cells — needed so the search-field
 * label and caret land correctly when the label is Russian (multi-byte
 * source, fewer rendered glyphs). ASCII bytes and Cyrillic codepoints
 * count as 1 each; out-of-range codepoints also count as 1 ('?'). */
static int cb_glyph_count(const char *s)
{
    if (!s) return 0;
    const char *p = s;
    int n = 0;
    while (*p) {
        if ((uint8_t)*p < 0x80) {
            p++;
        } else {
            (void)UTF8_ReadCodePoint(&p);
        }
        n++;
    }
    return n;
}

/* Word-wrap helper: print `text` into a column of width `w_chars` starting
 * at (x, y), advancing y by one CB_ROW_H per line. Returns final y.
 *
 * UTF-8 safe: w_chars is a glyph-cell count, but text[i] indexing is in
 * BYTES. Cyrillic codepoints in CP1251-driven layout occupy 2 UTF-8 bytes
 * per glyph cell, so the loop must walk by codepoint and track byte
 * offsets and glyph counts as two independent quantities. The previous
 * implementation conflated them and produced visible duplication / mid-
 * word breaks in RU detail text (al_hrtf, _q2prox_cfg_do_defaults,
 * al_eax_explosion_late were the canonical reproductions).
 *
 * For each line:
 *   - walk codepoints up to w_chars glyph cells;
 *   - remember the last ' ' position as both byte offset and glyph index;
 *   - if we hit a space-boundary mid-line and there's more text, break
 *     there; otherwise consume the whole walked range;
 *   - draw the chunk by glyph count, advance the source pointer by byte
 *     count — the two stay in lockstep. */
static int cb_draw_wrapped(int x, int y, int w_chars, const char *text, int font)
{
    if (!text || !*text) return y;
    while (*text) {
        const char *p              = text;
        const char *last_space_p   = NULL;  /* byte position of last ' ' */
        int         last_space_g   = 0;     /* glyph count up to last ' ' */
        int         glyphs         = 0;

        while (*p && glyphs < w_chars) {
            uint8_t c0 = (uint8_t)*p;
            if (c0 == ' ') {
                last_space_p = p;
                last_space_g = glyphs;
            }
            if (c0 < 0x80) {
                p++;
            } else {
                (void)UTF8_ReadCodePoint(&p);   /* advances p past codepoint */
            }
            glyphs++;
        }

        int chunk_bytes;
        int chunk_glyphs;
        if (*p && last_space_p) {
            /* Wrap at last space — keeps whole words intact. */
            chunk_bytes  = (int)(last_space_p - text);
            chunk_glyphs = last_space_g;
        } else {
            /* Either end-of-string or no space found within w_chars —
             * emit the full walked range. */
            chunk_bytes  = (int)(p - text);
            chunk_glyphs = glyphs;
        }

        if (chunk_bytes == 0) {
            /* Forward-progress guard: w_chars must be > 0 for this code
             * path to be useful, but if a single codepoint somehow
             * exceeds w_chars (degenerate w_chars == 0), force one
             * codepoint of progress so we don't spin. */
            const char *q = text;
            if ((uint8_t)*q < 0x80) {
                if (*q) q++;
            } else {
                (void)UTF8_ReadCodePoint(&q);
            }
            chunk_bytes  = (int)(q - text);
            chunk_glyphs = chunk_bytes ? 1 : 0;
            if (chunk_bytes == 0) break;
        }

        cb_draw_string(x, y, chunk_glyphs, text, font);
        y += CB_ROW_H;
        text += chunk_bytes;
        while (*text == ' ') text++;
    }
    return y;
}

/* If `len` bytes of `src` ends in the middle of a UTF-8 multi-byte
 * sequence, back `len` up to the previous codepoint boundary so the
 * truncated copy is still a valid UTF-8 string. Returns the safe length.
 * `". "` and `" | "` splits used by the callers can never false-match
 * inside a UTF-8 multi-byte sequence (Cyrillic continuation bytes are
 * 0x80..0xBF, never ASCII), so the only way to land mid-codepoint is
 * sentence-buffer overflow truncation. */
static int cb_utf8_safe_len(const char *src, int len)
{
    while (len > 0) {
        uint8_t c = (uint8_t)src[len - 1];
        if (c < 0x80) return len;                 /* ASCII byte — boundary */
        if ((c & 0xC0) == 0xC0) return len - 1;   /* lead byte — drop it   */
        if ((c & 0xC0) == 0x80) { len--; continue; } /* continuation — back up */
        return len;
    }
    return 0;
}

/* Draw a description split on `". "` sentence boundaries, each sentence
 * wrapped to `w_chars`. Mirrors the console PrintSuffix layout. The split
 * pattern is pure ASCII so it cannot false-match inside a Cyrillic UTF-8
 * codepoint. Buffer is sized for the longest current Russian sentence
 * (~400 bytes for `allow_download_textures`) with comfortable headroom. */
static int cb_draw_sentences(int x, int y, int w_chars, const char *text, int font)
{
    if (!text) return y;
    const char *p = text;
    while (*p) {
        const char *end = strstr(p, ". ");
        int slen = end ? (int)(end - p) + 1 : (int)strlen(p);

        char sentence[1024];
        if (slen >= (int)sizeof(sentence))
            slen = cb_utf8_safe_len(p, (int)sizeof(sentence) - 1);
        memcpy(sentence, p, slen);
        sentence[slen] = '\0';

        y = cb_draw_wrapped(x, y, w_chars, sentence, font);
        if (!end) break;
        p = end + 2;
    }
    return y;
}

/* Draw an enum values list (pipe-separated `0=meaning | 1=other | ...`),
 * each item on its own logical line. Each item then word-wraps inside the
 * available width. ` | ` split is pure ASCII — cannot false-match inside
 * UTF-8. Buffer sized for the longest current Russian enum item
 * (~150 bytes) with comfortable headroom. */
static int cb_draw_enum(int x, int y, int w_chars, const char *text, int font)
{
    if (!text) return y;
    if (!strstr(text, " | "))
        return cb_draw_wrapped(x, y, w_chars, text, font);
    const char *p = text;
    while (*p) {
        const char *end = strstr(p, " | ");
        int ilen = end ? (int)(end - p) : (int)strlen(p);

        char item[1024];
        if (ilen >= (int)sizeof(item))
            ilen = cb_utf8_safe_len(p, (int)sizeof(item) - 1);
        memcpy(item, p, ilen);
        item[ilen] = '\0';

        y = cb_draw_wrapped(x, y, w_chars, item, font);
        if (!end) break;
        p = end + 3;
    }
    return y;
}

/* Draw a string that contains explicit newlines (the catalog's option
 * lists), word-wrapping each physical line inside the pane. cb_draw_wrapped
 * has no concept of '\n' — it would render one as a glyph. */
static int cb_draw_lines(int x, int y, int w_chars, const char *text, int font)
{
    if (!text || !*text) return y;
    char line[256];
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = 0;
        y = line[0] ? cb_draw_wrapped(x, y, w_chars, line, font)
                    : y + CB_ROW_H;
        if (!nl) break;
        p = nl + 1;
    }
    return y;
}

/* Lay out (or render) the selected NATIVE console command's card.  Same
 * measure/draw contract as the cvar block: called once with
 * cb_measure_mode set to learn the content height, then again for real
 * inside the pane's clip rect.  Returns the final y.
 *
 * The card deliberately leads with the canonical name, the type badge and
 * the risk badge: a user must be able to see that `unbindall` erases every
 * binding and that `quit` exits, without running either. */
typedef struct {
    const char *name;
    cb_faq_link_t kind;
    int left, right, top, bottom;
} cb_faq_hit_t;
static cb_faq_hit_t cb_faq_hits[CB_FAQ_MAX_LINKS];
static int cb_faq_hit_count;

static const char *cb_faq_link_label(cb_faq_link_t kind, const char *name)
{
    if (kind == FAQ_QUICK) {
        for (int i = 0; i < Q2PROX_QuickCommand_Count(); i++) {
            const q2prox_quick_command_t *cmd = Q2PROX_QuickCommand_Get(i);
            if (!strcmp(cmd->id, name)) return cb_lang_is_ru() ? cmd->ru_primary_utf8 : cmd->en_primary;
        }
    } else if (kind == FAQ_MENU) {
        const menuFrameWork_t *menu = UI_FindMenu(name);
        if (menu) {
            if (cb_lang_is_ru() && menu->title_ru) return menu->title_ru;
            if (menu->title) return menu->title;
        }
    }
    return name;
}

static int cb_draw_faq_detail(const cb_faq_t *faq, int x, int y, int width, int font)
{
    const cb_faq_text_t *text = &faq->text[cb_lang_is_ru()];
    const int gap = max(2, CB_ROW_H / 2);
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(154, 207, 245, 255)));
    y = cb_draw_wrapped(x, y, width, text->question, font) + gap;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(225, 225, 225, 255)));
    y = cb_draw_wrapped(x, y, width, text->answer, font) + gap;
    for (const char *const *p = text->paragraphs; *p; p++)
        y = cb_draw_wrapped(x, y, width, *p, font) + gap;

    static const char *const labels[][2] = {
        {"Settings", "Настройки"}, {"Console commands", "Консольные команды"},
        {"Shortcuts", "Быстрые команды"}, {"Menu pages", "Страницы меню"}
    };
    for (int kind = 0; kind < FAQ_LINK_TYPES; kind++) {
        const char *const *link = faq->links[kind];
        if (!*link) continue;
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(225, 225, 225, 255)));
        y = cb_draw_wrapped(x, y, width, labels[kind][cb_lang_is_ru()], font);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(154, 207, 245, 255)));
        for (; *link; link++) {
            int top = y;
            const char *label = cb_faq_link_label(kind, *link);
            y = cb_draw_wrapped(x, y, width, label, font);
            if (!cb_measure_mode && y > cb_detail_y && top < cb_detail_y + cb_detail_pane_h) {
                cb_faq_hits[cb_faq_hit_count++] = (cb_faq_hit_t){
                    *link, kind, x, x + cb_text_pixel_width(min(width, cb_glyph_count(label))),
                    max(top, cb_detail_y), min(y, cb_detail_y + cb_detail_pane_h)};
            }
        }
        y += gap;
    }
    return y;
}

static int cb_draw_native_detail_block(const q2px_cmdcat_entry_t *e,
                                       int dx, int dy, int dw_chars,
                                       uint8_t a8, int font_pic)
{
    bool ru = cb_lang_is_ru();

    /* Canonical command name. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 255, 200, 255)));
    dy = cb_draw_wrapped(dx, dy, dw_chars, e->name, font_pic);

    /* Type badge — this is a real console command, not a `/` shortcut. */
    {
        const char *badge = ru ? "команда консоли" : "console command";
        int badge_len = cb_glyph_count(badge);
        if (!cb_measure_mode)
            R_DrawFill32(dx, dy, CB_FONT_W * (badge_len + 2), CB_ROW_H,
                         MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(60, 90, 140, a8)));
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 240, 255, 255)));
        cb_draw_string(dx + CB_FONT_W, dy + 1, badge_len, badge, font_pic);
        dy += CB_ROW_H;
    }

    /* Risk badge — honest about side effects. */
    {
        const char *risk = ru ? Q2PX_CmdCatalog_RiskNameRU(e->risk)
                              : Q2PX_CmdCatalog_RiskNameEN(e->risk);
        int risk_len = cb_glyph_count(risk);
        uint32_t col;
        switch (e->risk) {
        case Q2PX_CMDCAT_RISK_DESTRUCTIVE: col = MakeColor(150, 50, 50, a8); break;
        case Q2PX_CMDCAT_RISK_WRITES_FILE: col = MakeColor(130, 110, 40, a8); break;
        case Q2PX_CMDCAT_RISK_NETWORK:     col = MakeColor(60, 110, 110, a8); break;
        case Q2PX_CMDCAT_RISK_SESSION:     col = MakeColor(70, 80, 110, a8); break;
        default:                           col = MakeColor(55, 70, 55, a8); break;
        }
        if (!cb_measure_mode)
            R_DrawFill32(dx, dy, CB_FONT_W * (risk_len + 2), CB_ROW_H, col);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 235, 235, 255)));
        cb_draw_string(dx + CB_FONT_W, dy + 1, risk_len, risk, font_pic);
        dy += CB_ROW_H + CB_PAD;
    }

    /* Title. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(160, 200, 240, 255)));
    dy = cb_draw_wrapped(dx, dy, dw_chars, ru ? e->ru_title : e->en_title, font_pic);
    dy += CB_PAD;

    /* Availability — a row whose command is not registered right now says
     * so instead of pretending it will work. */
    if (!Q2PX_CmdCatalog_Available(e)) {
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 140, 140, 255)));
        dy = cb_draw_wrapped(dx, dy, dw_chars,
                             ru ? "Недоступна в этой сборке: команда сейчас не "
                                  "зарегистрирована."
                                : "Not available in this build: the command is "
                                  "not registered right now.",
                             font_pic);
        dy += CB_PAD;
    }

    /* Syntax. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
    dy = cb_draw_wrapped(dx, dy, dw_chars, ru ? "Синтаксис:" : "Syntax:", font_pic);
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 230, 160, 255)));
    dy = cb_draw_wrapped(dx + CB_FONT_W * 2, dy, dw_chars - 2, e->syntax, font_pic);

    /* Options, one per line. */
    {
        const char *opts = ru ? e->ru_options : e->en_options;
        if (opts && *opts) {
            dy += CB_PAD;
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
            dy = cb_draw_wrapped(dx, dy, dw_chars, ru ? "Ключи:" : "Options:", font_pic);
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(190, 210, 190, 255)));
            dy = cb_draw_lines(dx + CB_FONT_W * 2, dy, dw_chars - 2, opts, font_pic);
        }
    }

    /* Example. */
    if (e->example && *e->example) {
        dy += CB_PAD;
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
        dy = cb_draw_wrapped(dx, dy, dw_chars, ru ? "Пример:" : "Example:", font_pic);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 230, 160, 255)));
        dy = cb_draw_wrapped(dx + CB_FONT_W * 2, dy, dw_chars - 2, e->example, font_pic);
    }

    /* Sibling command names (the screenshot format variants). */
    if (e->variants && *e->variants) {
        dy += CB_PAD;
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
        dy = cb_draw_wrapped(dx, dy, dw_chars,
                             ru ? "Варианты:" : "Variants:", font_pic);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(180, 210, 240, 255)));
        dy = cb_draw_wrapped(dx + CB_FONT_W * 2, dy, dw_chars - 2,
                             e->variants, font_pic);
    }

    /* Group. */
    dy += CB_PAD;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(160, 180, 200, 255)));
    {
        char buf[192];
        Q_snprintf(buf, sizeof(buf), "%s%s", ru ? "Раздел: " : "Category: ",
                   ru ? Q2PX_CmdCatalog_GroupNameRU(e->group)
                      : Q2PX_CmdCatalog_GroupNameEN(e->group));
        dy = cb_draw_wrapped(dx, dy, dw_chars, buf, font_pic);
    }

    /* What Enter does — stated, because it is deliberately NOT execution. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(160, 180, 200, 255)));
    {
        char buf[192];
        Q_snprintf(buf, sizeof(buf), "%s%s ",
                   ru ? "Enter: подставить в консоль: " : "Enter: prefill console: ",
                   e->name);
        dy = cb_draw_wrapped(dx, dy, dw_chars, buf, font_pic);
    }

    /* Description. */
    dy += CB_PAD;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 220, 220, 255)));
    dy = cb_draw_wrapped(dx, dy, dw_chars, ru ? e->ru_desc : e->en_desc, font_pic);

    return dy;
}

/* Lay out (or render) the selected cvar's detail block. Called twice per
 * frame: first in measure mode (cb_measure_mode == true) to learn total
 * content height for scroll clamping, then in draw mode with a clip rect
 * applied to the pane bounds. Returns the final y after all content. */
static int cb_draw_detail_block(const q2prox_cvar_info_t *e,
                                int dx, int dy, int dw_chars,
                                uint8_t a8, int font_pic)
{
    /* Name. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255)));
    dy = cb_draw_wrapped(dx, dy, dw_chars, e->name, font_pic);

    /* Source badge. */
    int badge_len = (int)strlen(cb_source_label(e->source));
    if (!cb_measure_mode)
        R_DrawFill32(dx, dy, CB_FONT_W * (badge_len + 2), CB_ROW_H,
                     cb_source_color(e->source, a8));
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(20, 20, 20, 255)));
    cb_draw_string(dx + CB_FONT_W, dy + 1, badge_len,
                   cb_source_label(e->source), font_pic);
    dy += CB_ROW_H + CB_PAD;

    /* Q2PRO-X 2026-08-09 — session-only badge, derived from the FLAG the
     * common policy layer stamped, never from the spelling of the name.  A
     * user who changes a diagnostic here must be able to see that it will not
     * be there next launch, and that no cfg can bring it back. */
    {
        const cvar_t *var = e->name ? Cvar_FindVar(e->name) : NULL;

        if (var && (var->flags & CVAR_SESSION_ONLY)) {
            static const char badge[] =
                "current session; resets on restart; never loaded from cfg";
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 210, 120, 255)));
            cb_draw_string(dx, dy, dw_chars, badge, font_pic);
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(240, 240, 240, 255)));
            dy += CB_ROW_H;
        }
    }

    /* Current value. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(170, 200, 255, 255)));
    cb_draw_string(dx, dy, dw_chars, cb_L_current_value(), font_pic);
    dy += CB_ROW_H;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(240, 240, 240, 255)));
    dy = cb_draw_wrapped(dx + CB_FONT_W * 2, dy, dw_chars - 2,
                         cb_cvar_value_str(e->name), font_pic);
    dy += CB_PAD / 2;

    /* Description (RU or EN per cb_desc_text, safe EN fallback). */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(140, 220, 140, 255)));
    cb_draw_string(dx, dy, dw_chars, cb_L_description(), font_pic);
    dy += CB_ROW_H;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(230, 230, 230, 255)));
    {
        const char *desc = cb_desc_text(e);
        dy = cb_draw_sentences(dx + CB_FONT_W * 2, dy, dw_chars - 2,
                               *desc ? desc : cb_L_no_description(), font_pic);
    }
    dy += CB_PAD / 2;

    /* Values (RU or EN per cb_values_text). */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, MakeColor(140, 220, 220, 255)));
    cb_draw_string(dx, dy, dw_chars, cb_L_values(), font_pic);
    dy += CB_ROW_H;
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(230, 230, 230, 255)));
    {
        const char *vals = cb_values_text(e);
        dy = cb_draw_enum(dx + CB_FONT_W * 2, dy, dw_chars - 2,
                          *vals ? vals : "?", font_pic);
    }

    return dy;
}

static void cb_draw_header_title(int x, int y, int max_chars, int font_pic)
{
    const char *title = cb_menu_pick ? (cb_lang_is_ru() ? "Добавить в личное меню" : "Add to My menus") : cb_L_title();
    const char *hint_tab = cb_L_hint_tab();
    const char *hint_esc = cb_L_hint_esc();
    const int sep_g = 2;
    int title_g = cb_glyph_count(title);
    int tab_g = cb_glyph_count(hint_tab);
    int esc_g = cb_glyph_count(hint_esc);
    bool show_tab = true;
    bool show_esc = true;
    int needed;
    int drawn;

    if (max_chars <= 0)
        return;

    needed = title_g + sep_g + tab_g + sep_g + esc_g;
    if (needed > max_chars)
        show_tab = false;

    needed = title_g + (show_esc ? sep_g + esc_g : 0);
    if (needed > max_chars)
        show_esc = false;

    drawn = title_g;
    if (drawn > max_chars)
        drawn = max_chars;
    cb_draw_string(x, y, drawn, title, font_pic);
    if (drawn < title_g)
        return;
    x += drawn * CB_FONT_W;
    max_chars -= drawn;

    if (show_tab) {
        if (max_chars < sep_g + tab_g)
            return;
        x += sep_g * CB_FONT_W;
        max_chars -= sep_g;
        cb_draw_string(x, y, tab_g, hint_tab, font_pic);
        x += tab_g * CB_FONT_W;
        max_chars -= tab_g;
    }

    if (show_esc) {
        if (max_chars < sep_g + esc_g)
            return;
        x += sep_g * CB_FONT_W;
        cb_draw_string(x, y, esc_g, hint_esc, font_pic);
    }
}
/* The Commands view caches a built row table.  If any command was
 * registered or removed since it was built - a mod loading, a renderer
 * teardown, `vid_restart` - it has to be rebuilt before it is read, so the
 * catalog can never show a command that no longer exists or miss one that
 * just appeared.
 *
 * This is a seam on purpose.  The test used to rebuild the view by hand and
 * then assert that it was fresh, which passes whether or not production
 * ever invalidates anything; both the draw path and the fixture go through
 * here now, so removing the test below fails the fixture. */
static void cb_ensure_command_view_fresh_(void)
{
    if (!cb_entries_built || cb_registry_cvars != Cvar_RegistryGeneration()
        || cb_registry_commands != Cmd_RegistryGeneration()) {
        char saved[160];
        Q_strlcpy(saved, cb_row_stable_id(cb_selected), sizeof(saved));
        cb_build_entries();
        cb_rebuild_sorted();
        for (int i = 0; i < cb_num_sorted && *saved; i++)
            if (!strcmp(saved, cb_row_stable_id(i))) { cb_selected = i; break; }
    }
}

void CB_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!cb_visible)
        return;

    if (!cb_entries_built) {
        cb_build_entries();
        cb_rebuild_sorted();
    }

    cb_ensure_command_view_fresh_();

    /* Browser-local opacity intentionally does NOT follow scr_alpha.
     * User requirement: cvar browser opacity is controlled by
     * cl_cvar_browser_alpha alone, with only the optional OLED UI
     * breathing layer modulating it when that subfeature is enabled. */
    cb_ui_alpha = SCR_OledGetUiAlpha();
    float alpha = cb_alpha_cvar ? cb_alpha_cvar->value : 0.92f;
    if (alpha < 0.05f) alpha = 0.05f;
    if (alpha > 1.0f)  alpha = 1.0f;
    alpha *= cb_ui_alpha;
    uint8_t a8 = (uint8_t)(alpha * 255.0f);

    cb_compute_layout(hud_width, hud_height);

    /* Browser draw is a top-level pass above several other 2D layers.
     * Reset the color state here so stale alt-color / alpha from prior
     * draws cannot bleed into the custom browser font atlas path. */
    R_ClearColor();
    R_SetAlpha(cb_ui_alpha);

    /* Window fill + 1-px frame. */
    R_DrawFill32(cb_win_x, cb_win_y, cb_win_w, cb_win_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(10, 10, 15, a8)));
    R_DrawFill32(cb_win_x, cb_win_y, cb_win_w, 1,            MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(cb_win_x, cb_win_y + cb_win_h - 1, cb_win_w, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(cb_win_x, cb_win_y, 1, cb_win_h,            MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    R_DrawFill32(cb_win_x + cb_win_w - 1, cb_win_y, 1, cb_win_h, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));

    /* Header strip + title. */
    R_DrawFill32(cb_win_x + 1, cb_win_y + 1, cb_win_w - 2, CB_HEADER_H,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, MakeColor(30, 30, 50, a8)));
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TITLE, MakeColor(200, 220, 255, 255)));
    int title_w_chars = (cb_win_w - CB_PAD * 2 - cb_close_w - cb_cfg_w
                         - cb_lang_en_w - cb_lang_ru_w - cb_copy_w - 10) / CB_FONT_W;
    cb_draw_header_title(cb_win_x + CB_PAD, cb_win_y + max(1, (CB_HEADER_H - CB_FONT_H) / 2),
                         title_w_chars, font_pic);

    int mx, my;
    cb_get_hud_mouse(&mx, &my);

    bool cfg_hover = (mx >= cb_cfg_x && mx < cb_cfg_x + cb_cfg_w
                   && my >= cb_cfg_y && my < cb_cfg_y + cb_cfg_h);
    R_DrawFill32(cb_cfg_x, cb_cfg_y, cb_cfg_w, cb_cfg_h,
                 cfg_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(70, 80, 110, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8)));
    cb_draw_gear_icon(cb_cfg_x, cb_cfg_y, cb_cfg_w, cb_cfg_h,
                      cfg_hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 220, 255, 255)));

    /* Fullscreen toggle [F] / [W] — green-tinted when fullscreen
     * is on so the active state is obvious. */
    bool fs_on = cb_fullscreen_on();
    bool fs_hover = (mx >= cb_fs_x && mx < cb_fs_x + cb_fs_w
                  && my >= cb_fs_y && my < cb_fs_y + cb_fs_h);
    uint32_t fs_bg = fs_on
        ? (fs_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(70, 110, 80, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(45, 75, 55, a8)))
        : (fs_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(70, 80, 110, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8)));
    R_DrawFill32(cb_fs_x, cb_fs_y, cb_fs_w, cb_fs_h, fs_bg);
    cb_set_color(fs_hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255))
                          : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(200, 220, 255, 255)));
    /* Q2PRO-X 2026-04-26: always show "F" — the green background tint
     * already conveys "fullscreen active" state.  The previous F↔W
     * swap was confusing (W is not a recognizable "windowed" symbol;
     * users expected the F glyph to identify the fullscreen control).
     */
    const char *fs_label = "F";
    cb_draw_string(cb_button_label_x(cb_fs_x, cb_fs_w, 1),
                   cb_button_label_y(cb_fs_y, cb_fs_h), 1, fs_label, font_pic);

    /* En / Ru language buttons — active language draws highlighted. */
    bool en_active = !cb_lang_is_ru();
    bool ru_active = cb_lang_is_ru();
    bool en_hover = (mx >= cb_lang_en_x && mx < cb_lang_en_x + cb_lang_en_w
                  && my >= cb_lang_en_y && my < cb_lang_en_y + cb_lang_en_h);
    bool ru_hover = (mx >= cb_lang_ru_x && mx < cb_lang_ru_x + cb_lang_ru_w
                  && my >= cb_lang_ru_y && my < cb_lang_ru_y + cb_lang_ru_h);
    R_DrawFill32(cb_lang_en_x, cb_lang_en_y, cb_lang_en_w, cb_lang_en_h,
                 en_active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(80, 130, 200, a8))
                           : (en_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(60, 70, 100, a8))
                                       : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8))));
    cb_set_color(en_active ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(180, 180, 200, 255)));
    cb_draw_string(cb_button_label_x(cb_lang_en_x, cb_lang_en_w, 2),
                   cb_button_label_y(cb_lang_en_y, cb_lang_en_h), 2, "En", font_pic);

    R_DrawFill32(cb_lang_ru_x, cb_lang_ru_y, cb_lang_ru_w, cb_lang_ru_h,
                 ru_active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(80, 130, 200, a8))
                           : (ru_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(60, 70, 100, a8))
                                       : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8))));
    cb_set_color(ru_active ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(180, 180, 200, 255)));
    cb_draw_string(cb_button_label_x(cb_lang_ru_x, cb_lang_ru_w, 2),
                   cb_button_label_y(cb_lang_ru_y, cb_lang_ru_h), 2, "Ru", font_pic);

    /* Copy button. Flashes briefly after a successful copy. */
    bool copy_hover = (mx >= cb_copy_x && mx < cb_copy_x + cb_copy_w
                    && my >= cb_copy_y && my < cb_copy_y + cb_copy_h);
    bool copy_flash = (cls.realtime - cb_copy_flash_time < 800);
    R_DrawFill32(cb_copy_x, cb_copy_y, cb_copy_w, cb_copy_h,
                 copy_flash ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(80, 160, 80, a8))
                            : (copy_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 70, 100, a8))
                                          : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(40, 45, 65, a8))));
    cb_set_color(copy_flash ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 255, 200, 255))
                            : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 220, 200, 255)));
    {
        /* Button label is normally "Copy" / "Копировать"; flashes to
         * the longer toast "Copied description" / "Описание скопировано"
         * for 800 ms after a successful copy. If the full label does not
         * fit the current button width, fall back to compact C/К. */
        const char *label = copy_flash ? cb_L_copied() : cb_L_copy();
        const char *compact = cb_L_copy_compact();
        int max = cb_button_text_capacity(cb_copy_w);
        int glyphs = cb_glyph_count(label);
        if (glyphs > max) {
            label = compact;
            glyphs = cb_glyph_count(label);
        }
        if (glyphs > max) glyphs = max;
        cb_draw_string(cb_button_label_x(cb_copy_x, cb_copy_w, glyphs),
                       cb_button_label_y(cb_copy_y, cb_copy_h),
                       glyphs, label, font_pic);
    }

    /* Close button [X]. */
    bool close_hover = (mx >= cb_close_x && mx < cb_close_x + cb_close_w
                     && my >= cb_close_y && my < cb_close_y + cb_close_h);
    R_DrawFill32(cb_close_x, cb_close_y, cb_close_w, cb_close_h,
                 close_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(180, 50, 50, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 30, 30, a8)));
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255)));
    cb_draw_string(cb_button_label_x(cb_close_x, cb_close_w, 1),
                   cb_button_label_y(cb_close_y, cb_close_h), 1, "X", font_pic);

    /* Search field. */
    R_DrawFill32(cb_list_x, cb_search_y, cb_list_w, CB_SEARCH_H,
                 MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(20, 20, 30, a8)));
    R_DrawFill32(cb_list_x, cb_search_y + CB_SEARCH_H - 1, cb_list_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(80, 80, 100, a8)));
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(150, 180, 220, 255)));
    const char *search_label = cb_L_search();
    /* Glyph-cell count of the label — works for both ASCII and
     * Cyrillic UTF-8, so caret placement stays correct when the
     * language is Russian. + 1 for the trailing space. */
    int label_glyphs = cb_glyph_count(search_label);
    int search_label_x = cb_list_x + cb_inner_pad;
    int search_text_x = search_label_x + cb_text_pixel_width(label_glyphs) + CB_ADVANCE_W;
    int search_text_y = cb_search_y + max(1, (CB_SEARCH_H - CB_FONT_H) / 2);

    /* Q2PRO-X 2026-04-28 review tail: cb_search_len is a BYTE count
     * (UTF-8 search input); caret X and Ctrl+A highlight width need
     * the rendered glyph-cell count, not bytes, otherwise Cyrillic
     * (2 bytes per glyph) drifts the caret/highlight to the right. */
    int search_glyphs = cb_glyph_count(cb_search_buf);

    /* Select-all highlight — drawn before text so text renders on top. */
    if (cb_search_all_sel && cb_search_len > 0) {
        int sel_x = search_text_x;
        R_DrawFill32(sel_x, search_text_y, cb_text_pixel_width(search_glyphs), CB_FONT_H,
                     MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(50, 100, 180, 140)));
    }

    cb_draw_string(search_label_x, search_text_y, label_glyphs, search_label, font_pic);
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, MakeColor(240, 240, 240, 255)));
    /* Reserve 3 glyphs at the right for the clear button when search is non-empty. */
    int search_right = cb_search_len > 0
                     ? cb_srch_clr_x - cb_inner_pad
                     : cb_list_x + cb_list_w - cb_inner_pad;
    int search_text_max = cb_text_capacity(search_right - search_text_x);
    if (search_text_max < 0) search_text_max = 0;
    cb_draw_string(search_text_x,
                   search_text_y,
                   search_text_max,
                   cb_search_len ? cb_search_buf : cb_L_type_to_filter(),
                   font_pic);
    /* Blinking caret — hidden when select-all is active (highlight replaces it). */
    if (!cb_search_all_sel && (cls.realtime / 400) & 1) {
        int caret_x = search_text_x + cb_text_pixel_width(search_glyphs);
        R_DrawFill32(caret_x, search_text_y - 1, 1, CB_FONT_H,
                     MenuColors_Get(MENU_COLOR_WINDOW_FIELD_TEXT, MakeColor(240, 240, 240, a8)));
    }
    /* Clear button [x] — appears when search field is non-empty. */
    if (cb_search_len > 0) {
        bool clr_hover = (mx >= cb_srch_clr_x && mx < cb_srch_clr_x + cb_srch_clr_w
                       && my >= cb_srch_clr_y && my < cb_srch_clr_y + cb_srch_clr_h);
        cb_set_color(clr_hover ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(255, 100, 100, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_ERROR, MakeColor(160, 100, 100, 255)));
        cb_draw_string(cb_srch_clr_x + CB_FONT_W, search_text_y, 1, "x", font_pic);
    }

    /* ----- Tab strip (Q2PRO-X 2026-04-26) ----- */
    for (int k = 0; k < CB_VIEW_COUNT; k++) {
        int tx = cb_tab_x[k], ty = cb_tab_y[k];
        int tw = cb_tab_w[k], th = cb_tab_h[k];
        bool active = (k == cb_view_kind);
        bool hover  = (mx >= tx && mx < tx + tw && my >= ty && my < ty + th);
        uint32_t bg = active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(80, 120, 180, a8))
                             : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(60, 70, 100, a8))
                                      : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(35, 40, 55, a8)));
        R_DrawFill32(tx, ty, tw, th, bg);
        /* 1-px bottom highlight on active tab so the eye anchors. */
        if (active)
            R_DrawFill32(tx, ty + th - 2, tw, 2, MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(160, 200, 255, a8)));
        cb_set_color(active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(255, 255, 255, 255))
                            : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(220, 230, 250, 255))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(180, 190, 210, 255))));
        const char *lbl = cb_view_label((cb_view_kind_t)k, cb_tab_short_labels);
        int g = cb_glyph_count(lbl);
        int lx = tx + (tw - g * CB_FONT_W) / 2;
        int ly = ty + max(1, (th - CB_FONT_H) / 2);
        cb_draw_string(lx, ly, g, lbl, font_pic);
    }

    /* List — split into NAME | VALUE sub-columns. */
    R_DrawFill32(cb_list_x, cb_list_y, cb_list_w, cb_list_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(18, 18, 24, a8)));

    /* Vertical separator between NAME and VALUE columns. */
    R_DrawFill32(cb_list_value_x - 1, cb_list_y, 1, cb_list_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(45, 50, 65, a8)));

    /* Reserve one glyph cell for the favorite marker between the
     * source dot and the name column. */
    int name_x = cb_list_x + 2 * CB_FONT_W + 4;
    int name_chars = cb_text_capacity(cb_list_value_x - 4 - name_x);
    int value_chars = cb_text_capacity(cb_list_value_w - 4);
    if (name_chars  < 1) name_chars  = 1;
    if (value_chars < 1) value_chars = 1;

    /* 2026-04-26: row highlights stop short of the scrollbar lane. */
    int row_highlight_w = cb_list_w - CB_SCROLLBAR_W;
    if (row_highlight_w < cb_list_w / 2) row_highlight_w = cb_list_w;


    bool grouped  = cb_is_grouped_view();

    for (int r = 0; r < cb_visible_rows; r++) {
        int idx = cb_scroll + r;
        if (idx >= cb_num_sorted) break;
        int y = cb_list_y + r * CB_ROW_H;

        bool selected = (idx == cb_selected);
        bool hover = (mx >= cb_list_x && mx < cb_list_x + row_highlight_w
                   && my >= y && my < y + CB_ROW_H);

        /* Q2PRO-X 2026-04-28 Phase 2: in Commands view, GROUP rows
         * render as a section header (caret + group name), span the
         * full row width, and aren't part of the cvar/source/favorite
         * gutter scheme.  COMMAND rows render as before but with a
         * one-glyph indent so the group hierarchy reads cleanly. */
        const cb_cmd_row_t *cmd_row = grouped ? cb_command_row_at(idx) : NULL;
        bool is_group = (cmd_row && cmd_row->type == CB_CMD_ROW_GROUP);

        if (selected && !is_group)
            R_DrawFill32(cb_list_x, y, row_highlight_w, CB_ROW_H, MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(45, 60, 95, a8)));
        else if (hover && !is_group)
            R_DrawFill32(cb_list_x, y, row_highlight_w, CB_ROW_H, MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(30, 35, 50, a8)));

        if (is_group) {
            /* Header band: subtle dark fill + caret + group name. */
            R_DrawFill32(cb_list_x, y, row_highlight_w, CB_ROW_H,
                         hover ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, MakeColor(40, 50, 70, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(28, 34, 48, a8)));
            bool native_group = !cb_in_debug_view()
                             && cmd_row->provider == CB_CMD_PROV_NATIVE;
            bool collapsed = cb_view_kind == CB_VIEW_FAQ ? (!cb_search_len && cb_faq_collapsed[cmd_row->data]) : cb_in_debug_view()
                ? cb_dbg_group_collapsed[cmd_row->data]
                : (native_group ? cb_native_group_collapsed[cmd_row->data]
                                : cb_cmd_group_collapsed[cmd_row->data]);
            const char *caret = collapsed ? "[+]" : "[-]";
            const char *group_name;
            if (cb_view_kind == CB_VIEW_FAQ)
                group_name = cb_faq_categories[cmd_row->data][cb_lang_is_ru()];
            else if (cb_in_debug_view())
                group_name = cb_lang_is_ru()
                    ? Q2PROX_CvarDebugGroupNameRU(cmd_row->data)
                    : Q2PROX_CvarDebugGroupNameEN(cmd_row->data);
            else if (native_group)
                group_name = cb_lang_is_ru()
                    ? Q2PX_CmdCatalog_GroupNameRU(cmd_row->data)
                    : Q2PX_CmdCatalog_GroupNameEN(cmd_row->data);
            else
                group_name = cb_lang_is_ru()
                    ? Q2PROX_QuickCommand_GroupNameRU(cmd_row->data)
                    : Q2PROX_QuickCommand_GroupNameEN(cmd_row->data);
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(180, 200, 240, 255)));
            cb_draw_string(cb_list_x + 2, y + 1, 3, caret, font_pic);
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 230, 250, 255)));
            int header_chars = cb_text_capacity(cb_list_w - CB_SCROLLBAR_W -
                                                4 * CB_FONT_W);
            if (header_chars < 1) header_chars = 1;
            cb_draw_string(cb_list_x + 4 * CB_FONT_W, y + 1,
                           header_chars, group_name ? group_name : "", font_pic);
            continue;
        }

        if (cb_faq_at(idx)) {
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(135, 211, 240, 255)));
            cb_draw_string(cb_list_x + 2, y + 1, 1, "?", font_pic);
            cb_set_color(MenuColors_Get(selected ? MENU_COLOR_WINDOW_SELECTED_TEXT : MENU_COLOR_WINDOW_TEXT,
                                        MakeColor(225, 225, 225, 255)));
            cb_draw_string(name_x, y + 1, cb_text_capacity(cb_list_x + row_highlight_w - name_x - 2),
                           cb_row_display_name(idx), font_pic);
            continue;
        }
        bool commands = cb_row_is_command(idx);
        if (!commands) {
            const q2prox_cvar_info_t *e = cb_entry_at(idx);
            if (!e) continue;

            /* Source dot (2-wide colour block). */
            R_DrawFill32(cb_list_x + 2, y + 2, CB_FONT_W - 2, CB_FONT_H - 2,
                         cb_source_color(e->source, a8));

            /* Favorite marker.  Yellow `*` when favorited, dim grey `*`
             * otherwise.  Click handler in CB_KeyEvent K_MOUSE1 maps the
             * marker rect back to its row and toggles. */
            bool fav = CBS_IsFavorite(e->name);
            cb_set_color(fav ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 220, 100, 255))
                             : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(80, 85, 100, 255)));
            cb_draw_string(cb_list_x + CB_FONT_W + 2, y + 1, 1, "*", font_pic);
        } else {
            /* Q2PRO-X 2026-04-27: command rows have no source dot
             * (Q2PRO-X owns the entire commands list) and no favorite
             * marker (per TZ §1.3, favorites for commands are not in
             * this batch). Leave both gutters blank. */
        }

        /* Name (display). Command rows under a group header indent by
         * one glyph so the hierarchy reads. */
        int row_name_x = name_x;
        int name_w = name_chars;
        if (commands) {
            row_name_x += CB_FONT_W;
            name_w = cb_text_capacity(cb_list_value_x - 4 - row_name_x);
            if (name_w < 1) name_w = 1;
        }
        cb_set_color(selected ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(255, 255, 200, 255))
                              : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(210, 210, 210, 255)));
        cb_draw_string(row_name_x, y + 1, name_w, cb_row_display_name(idx), font_pic);

        /* Right-column value/title (truncated to fit). */
        cb_set_color(selected ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTED_TEXT, MakeColor(255, 230, 160, 255))
                              : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(160, 200, 240, 255)));
        cb_draw_string(cb_list_value_x + 2, y + 1,
                       value_chars, cb_row_display_value(idx), font_pic);
    }

    /* 2026-04-26: list scrollbar — server-browser style.  Drawn only
     * when content overflows; lane is reserved in layout regardless,
     * so column widths don't twitch.  Same colours/inset as
     * serverbrowser.c:2270 so the two surfaces match visually. */
    if (cb_num_sorted > cb_visible_rows) {
        int sbx = cb_list_x + cb_list_w - CB_SCROLLBAR_W;
        int sby = cb_list_y;
        int sbh = cb_list_h;
        cb_list_scroll_track_y = sby;
        cb_list_scroll_track_h = sbh;

        R_DrawFill32(sbx, sby, CB_SCROLLBAR_W, sbh, MenuColors_Get(MENU_COLOR_WINDOW_FIELD, MakeColor(20, 20, 30, a8)));

        int thumb_h = sbh * cb_visible_rows / cb_num_sorted;
        if (thumb_h < 8) thumb_h = 8;
        int range = sbh - thumb_h;
        int scroll_range = cb_num_sorted - cb_visible_rows;
        int thumb_y = sby + (scroll_range > 0
                             ? (range * cb_scroll) / scroll_range
                             : 0);
        if (thumb_y < sby) thumb_y = sby;
        if (thumb_y + thumb_h > sby + sbh) thumb_y = sby + sbh - thumb_h;

        bool thumb_hover = (mx >= sbx && mx < sbx + CB_SCROLLBAR_W
                         && my >= thumb_y && my < thumb_y + thumb_h)
                        || cb_list_scroll_dragging;
        R_DrawFill32(sbx + 1, thumb_y, CB_SCROLLBAR_W - 2, thumb_h,
                     thumb_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(80, 80, 120, a8))
                                 : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(50, 50, 80, a8)));
    } else {
        cb_list_scroll_track_y = cb_list_scroll_track_h = 0;
    }

    /* List footer count. */
    cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(140, 140, 160, 255)));
    char foot[64];
    if (cb_is_grouped_view()) {
        /* Group headers are not commands: count LEAVES, and against the
         * providers actually feeding this view.  The old line divided the
         * row count (headers included) by the cvar count, so the Commands
         * tab reported something like "154 / 1837". */
        Q_snprintf(foot, sizeof(foot), "%d / %d  ",
                   cb_cmd_leaf_shown, cb_cmd_leaf_total);
    } else {
        Q_snprintf(foot, sizeof(foot), "%d / %d  ",
                   cb_num_sorted, cb_entries_count + (cb_view_kind == CB_VIEW_ALL
                       ? CBR_CommandCount() + Q2PROX_QuickCommand_Count() : 0));
    }
    cb_draw_string(cb_list_x, cb_list_y + cb_list_h + 2,
                   (int)strlen(foot), foot, font_pic);

    /* Detail pane. */
    R_DrawFill32(cb_detail_x, cb_detail_y, cb_detail_w, cb_list_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(22, 24, 30, a8)));
    cb_detail_pane_h = cb_list_h;
    if (cb_selected != cb_prev_selected) {
        cb_detail_scroll_px = 0;
        cb_prev_selected = cb_selected;
        cb_clear_selection();
    }
    if (cb_selected >= 0 && cb_selected < cb_num_sorted
     && (cb_native_at(cb_selected) || cb_faq_at(cb_selected))) {
        /* Native console-command card.  Long enough to need the same
         * measure -> clamp -> clipped draw treatment the cvar pane uses. */
        const q2px_cmdcat_entry_t *n = cb_native_at(cb_selected);
        int dx = cb_detail_x + CB_PAD;
        int dy_top = cb_detail_y + CB_PAD;
        int dw_chars = (cb_detail_w - 2 * CB_PAD) / CB_FONT_W;

        cb_measure_mode = true;
        const cb_faq_t *faq = cb_faq_at(cb_selected);
        if (faq) dw_chars = max(1, cb_text_capacity(cb_detail_w-2*CB_PAD-CB_SCROLLBAR_W));
        int y_meas = faq ? cb_draw_faq_detail(faq, dx, dy_top, dw_chars, font_pic)
                         : cb_draw_native_detail_block(n, dx, dy_top, dw_chars, a8, font_pic);
        cb_measure_mode = false;
        cb_detail_content_h = y_meas - dy_top;

        int max_scroll = cb_detail_content_h - cb_detail_pane_h + 2 * CB_PAD;
        if (max_scroll < 0) max_scroll = 0;
        if (cb_detail_scroll_px > max_scroll) cb_detail_scroll_px = max_scroll;
        if (cb_detail_scroll_px < 0)          cb_detail_scroll_px = 0;

        clipRect_t clip = {
            cb_detail_x, cb_detail_x + cb_detail_w,
            cb_detail_y, cb_detail_y + cb_list_h
        };
        R_SetClipRect(&clip);
        cb_frag_count   = 0;
        cb_frag_capture = true;
        cb_faq_hit_count = 0;
        if (faq) cb_draw_faq_detail(faq, dx, dy_top-cb_detail_scroll_px, dw_chars, font_pic);
        else cb_draw_native_detail_block(n, dx, dy_top-cb_detail_scroll_px, dw_chars, a8, font_pic);
        cb_frag_capture = false;
        cb_draw_selection_highlights();
        R_SetClipRect(NULL);

        if (max_scroll > 0) {
            int track_x = cb_detail_x + cb_detail_w - CB_SCROLLBAR_W;
            int track_y = cb_detail_y;
            int track_h = cb_list_h;
            cb_detail_scroll_track_y = track_y;
            cb_detail_scroll_track_h = track_h;
            R_DrawFill32(track_x, track_y, CB_SCROLLBAR_W, track_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(20, 20, 30, a8)));
            int total_h = cb_detail_content_h + 2 * CB_PAD;
            int thumb_h = track_h * cb_detail_pane_h / total_h;
            if (thumb_h < 8) thumb_h = 8;
            int thumb_y = track_y
                        + (track_h - thumb_h) * cb_detail_scroll_px / max_scroll;
            bool thumb_hover = (mx >= track_x && mx < track_x + CB_SCROLLBAR_W
                             && my >= thumb_y && my < thumb_y + thumb_h)
                            || cb_detail_scroll_dragging;
            R_DrawFill32(track_x + 1, thumb_y, CB_SCROLLBAR_W - 2, thumb_h,
                         thumb_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(80, 80, 120, a8))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(50, 50, 80, a8)));
        } else {
            cb_detail_scroll_track_y = cb_detail_scroll_track_h = 0;
        }
    } else if (cb_selected >= 0 && cb_selected < cb_num_sorted && cb_command_at(cb_selected)) {
        /* Q2PRO-X 2026-04-27: Commands view detail pane — render a
         * compact card with primary command, aliases, action target
         * and localized description. Lower complexity than the
         * cvar detail block: no source attribution, no values
         * enumeration, no scroll handling needed (content fits). */
        const q2prox_quick_command_t *c = cb_command_at(cb_selected);
        int dx = cb_detail_x + CB_PAD;
        int dy = cb_detail_y + CB_PAD;
        int dw_chars = (cb_detail_w - 2 * CB_PAD) / CB_FONT_W;
        if (c) {
            bool ru = cb_lang_is_ru();

            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_WARNING, MakeColor(255, 255, 200, 255)));
            cb_draw_string(dx, dy, dw_chars,
                           ru ? c->ru_primary_utf8 : c->en_primary, font_pic);
            dy += CB_ROW_H;

            /* Type badge: a slash shortcut is not a console command, and
             * the two now sit in one list. */
            {
                const char *badge = ru ? "быстрая команда" : "quick shortcut";
                int badge_len = cb_glyph_count(badge);
                R_DrawFill32(dx, dy, CB_FONT_W * (badge_len + 2), CB_ROW_H,
                             MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(70, 100, 70, a8)));
                cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(235, 245, 235, 255)));
                cb_draw_string(dx + CB_FONT_W, dy + 1, badge_len, badge, font_pic);
                dy += CB_ROW_H;
            }

            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, MakeColor(160, 200, 240, 255)));
            cb_draw_string(dx, dy, dw_chars,
                           ru ? c->ru_title_utf8 : c->en_title, font_pic);
            dy += CB_ROW_H;

            /* Aliases line: pre-built UTF-8 CSV strings from ru_input.c. */
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(200, 200, 200, 255)));
            char aliases_buf[512];
            const char *aliases_label = ru ? "Алиасы: " : "Aliases: ";
            const char *aliases_csv = ru ? c->ru_aliases_csv : c->en_aliases_csv;
            Q_snprintf(aliases_buf, sizeof(aliases_buf), "%s%s",
                       aliases_label, aliases_csv ? aliases_csv : "");
            cb_draw_string(dx, dy, dw_chars, aliases_buf, font_pic);
            dy += CB_ROW_H;

            /* Action target. */
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(160, 180, 200, 255)));
            char action_buf[160];
            const char *action_label = ru ? "Действие: " : "Action: ";
            const char *action_cmd;
            if (c->browser_action && c->browser_action[0] == 0) {
                action_cmd = ru ? "(уже здесь)" : "(already here)";
            } else {
                action_cmd = (c->browser_action && *c->browser_action)
                           ? c->browser_action
                           : (c->console_action ? c->console_action : "");
            }
            Q_snprintf(action_buf, sizeof(action_buf), "%s%s",
                       action_label, action_cmd);
            cb_draw_string(dx, dy, dw_chars, action_buf, font_pic);
            dy += CB_ROW_H;

            /* Description (already UTF-8 in the table). */
            cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(220, 220, 220, 255)));
            const char *desc = ru ? c->ru_desc_utf8 : c->en_desc;
            if (desc && *desc) {
                cb_draw_string(dx, dy, dw_chars, desc, font_pic);
                dy += CB_ROW_H;
            }
        }
        cb_detail_content_h = 0;     /* short content; no scroll */
    } else if (cb_selected >= 0 && cb_selected < cb_num_sorted
               && cb_entry_at(cb_selected)) {
        const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
        int dx = cb_detail_x + CB_PAD;
        int dy_top = cb_detail_y + CB_PAD;
        int dw_chars = (cb_detail_w - 2 * CB_PAD) / CB_FONT_W;

        /* Measure pass — lay out the detail content without drawing, to
         * learn total content height so the scroll offset can be clamped
         * before the real draw. Required per round-3 §4.2: long `desc_ru`
         * must stay inside the detail pane and be reachable via scroll. */
        cb_measure_mode = true;
        int y_meas = cb_draw_detail_block(e, dx, dy_top, dw_chars, a8, font_pic);
        cb_measure_mode = false;
        cb_detail_content_h = y_meas - dy_top;

        int max_scroll = cb_detail_content_h - cb_detail_pane_h + 2 * CB_PAD;
        if (max_scroll < 0) max_scroll = 0;
        if (cb_detail_scroll_px > max_scroll) cb_detail_scroll_px = max_scroll;
        if (cb_detail_scroll_px < 0)          cb_detail_scroll_px = 0;

        /* Real pass with clip rect so nothing bleeds past pane bounds.
         * Fragment capture is enabled here so hit testing and selection
         * copy operate on the actually-rendered layout (scroll included). */
        clipRect_t clip = {
            cb_detail_x, cb_detail_x + cb_detail_w,
            cb_detail_y, cb_detail_y + cb_list_h
        };
        R_SetClipRect(&clip);
        cb_frag_count   = 0;
        cb_frag_capture = true;
        cb_draw_detail_block(e, dx, dy_top - cb_detail_scroll_px,
                             dw_chars, a8, font_pic);
        cb_frag_capture = false;
        /* Selection highlight rendered on top of text, inside the clip rect. */
        cb_draw_selection_highlights();
        R_SetClipRect(NULL);

        /* Scrollbar on the detail pane's right edge.  Server-browser
         * style for visual parity with the list scrollbar.  Only
         * drawn when content overflows the pane. */
        if (max_scroll > 0) {
            int track_x = cb_detail_x + cb_detail_w - CB_SCROLLBAR_W;
            int track_y = cb_detail_y;
            int track_h = cb_list_h;
            cb_detail_scroll_track_y = track_y;
            cb_detail_scroll_track_h = track_h;
            R_DrawFill32(track_x, track_y, CB_SCROLLBAR_W, track_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(20, 20, 30, a8)));
            int total_h = cb_detail_content_h + 2 * CB_PAD;
            int thumb_h = track_h * cb_detail_pane_h / total_h;
            if (thumb_h < 8) thumb_h = 8;
            int thumb_y = track_y
                        + (track_h - thumb_h) * cb_detail_scroll_px / max_scroll;
            bool thumb_hover = (mx >= track_x && mx < track_x + CB_SCROLLBAR_W
                             && my >= thumb_y && my < thumb_y + thumb_h)
                            || cb_detail_scroll_dragging;
            R_DrawFill32(track_x + 1, thumb_y, CB_SCROLLBAR_W - 2, thumb_h,
                         thumb_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(80, 80, 120, a8))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, MakeColor(50, 50, 80, a8)));
        } else {
            cb_detail_scroll_track_y = cb_detail_scroll_track_h = 0;
        }
    } else {
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(140, 140, 160, 255)));
        const char *empty;
        if (cb_view_kind == CB_VIEW_FAVORITES &&
            CBS_FavoriteCount() == 0 && cb_search_len == 0) {
            empty = cb_lang_is_ru() ? "(пока нет избранного)"
                                    : "(no favorites yet)";
        } else if (cb_num_sorted == 0) {
            empty = cb_L_no_matches();
        } else {
            empty = cb_L_nothing_selected();
        }
        cb_draw_string(cb_detail_x + CB_PAD, cb_detail_y + CB_PAD,
                       (cb_detail_w - 2 * CB_PAD) / CB_FONT_W,
                       empty, font_pic);
    }

    /* ----- Favorite button (Q2PRO-X 2026-04-26) -----
     * Drawn at the top-right of the detail pane, OUTSIDE the clip
     * rect and BEFORE/AFTER the fragment-capture pass so it never
     * enters the selectable text fragment table.  Hidden when no
     * cvar is selected. */
    if (cb_selected >= 0 && cb_selected < cb_num_sorted && cb_entry_at(cb_selected)) {
        const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
        bool is_fav = e && CBS_IsFavorite(e->name);
        const char *fav_label;
        if (cb_lang_is_ru())
            fav_label = is_fav ? "Убрать из избранного" : "В избранное";
        else
            fav_label = is_fav ? "Remove Fav"            : "Add to Fav";
        int g = cb_glyph_count(fav_label);
        cb_fav_w = g * CB_FONT_W + 2 * CB_TAB_PAD_X;
        if (cb_fav_w > cb_detail_w - 2 * CB_PAD)
            cb_fav_w = cb_detail_w - 2 * CB_PAD;
        cb_fav_h = CB_FONT_H + 6;
        cb_fav_x = cb_detail_x + cb_detail_w - cb_fav_w - CB_PAD;
        cb_fav_y = cb_detail_y + CB_PAD;
        cb_fav_visible = true;

        bool fav_hover = (mx >= cb_fav_x && mx < cb_fav_x + cb_fav_w
                       && my >= cb_fav_y && my < cb_fav_y + cb_fav_h);
        uint32_t fav_bg = is_fav
            ? (fav_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor(180, 140, 60,  a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(140, 100, 40,  a8)))
            : (fav_hover ? MenuColors_Get(MENU_COLOR_WINDOW_MUTED, MakeColor(70, 110, 170, a8))  : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor(50,  80, 130, a8)));
        R_DrawFill32(cb_fav_x, cb_fav_y, cb_fav_w, cb_fav_h, fav_bg);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255)));
        int lx = cb_fav_x + (cb_fav_w - g * CB_FONT_W) / 2;
        int ly = cb_fav_y + max(1, (cb_fav_h - CB_FONT_H) / 2);
        cb_draw_string(lx, ly, g, fav_label, font_pic);
    } else if (cb_in_commands_view()) {
        cb_fav_visible = false;
    } else {
        cb_fav_visible = false;
    }

    /* Q2PRO-X 2026-04-27: Execute / Выполнить button.  Always
     * rendered when a row is selected (cvar or command).  Sits
     * top-right of the detail pane when the favorite button is
     * hidden (commands view); sits BELOW the favorite button
     * otherwise.  Same minimal styling as the favorite button so
     * the two read as a button group. */
    if (cb_selected >= 0 && cb_selected < cb_num_sorted && !cb_faq_at(cb_selected) && cb_view_kind != CB_VIEW_FAQ) {
        const char *exec_label = cb_menu_pick ? (cb_lang_is_ru() ? "Выбрать" : "Select") :
            (cb_lang_is_ru() ? "Выполнить" : "Execute");
        int gx_count = cb_glyph_count(exec_label);
        cb_exec_w = gx_count * CB_FONT_W + 2 * CB_TAB_PAD_X;
        if (cb_exec_w > cb_detail_w - 2 * CB_PAD)
            cb_exec_w = cb_detail_w - 2 * CB_PAD;
        cb_exec_h = CB_FONT_H + 6;
        cb_exec_x = cb_detail_x + cb_detail_w - cb_exec_w - CB_PAD;
        cb_exec_y = cb_fav_visible
                  ? (cb_fav_y + cb_fav_h + 2)
                  : (cb_detail_y + CB_PAD);
        cb_exec_visible = true;

        bool exec_hover = (mx >= cb_exec_x && mx < cb_exec_x + cb_exec_w
                        && my >= cb_exec_y && my < cb_exec_y + cb_exec_h);
        uint32_t exec_bg = exec_hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, MakeColor( 80, 130,  90, a8))
                                      : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, MakeColor( 55,  95,  65, a8));
        R_DrawFill32(cb_exec_x, cb_exec_y, cb_exec_w, cb_exec_h, exec_bg);
        cb_set_color(MenuColors_Get(MENU_COLOR_WINDOW_TEXT, MakeColor(255, 255, 255, 255)));
        int lx2 = cb_exec_x + (cb_exec_w - gx_count * CB_FONT_W) / 2;
        int ly2 = cb_exec_y + max(1, (cb_exec_h - CB_FONT_H) / 2);
        cb_draw_string(lx2, ly2, gx_count, exec_label, font_pic);
    } else {
        cb_exec_visible = false;
    }

    /* Bottom-right resize grip — scaled triangular-dot pattern,
     * matching demo_browser/serverbrowser visuals.  Hidden in
     * fullscreen since the corner makes no sense there. */
    if (!cb_fullscreen_on()) {
        uint32_t gc = MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(60, 60, 80, a8));
        int gx = cb_grip_x;
        int gy = cb_grip_y;
        int dot = cb_grip_size / 4;  if (dot < 2) dot = 2;
        int o2  = cb_grip_size - dot;
        int o1  = cb_grip_size / 2 - dot / 2;
        int o0  = 0;
        R_DrawFill32(gx + o2, gy + o2, dot, dot, gc);
        R_DrawFill32(gx + o1, gy + o2, dot, dot, gc);
        R_DrawFill32(gx + o2, gy + o1, dot, dot, gc);
        R_DrawFill32(gx + o0, gy + o2, dot, dot, gc);
        R_DrawFill32(gx + o2, gy + o0, dot, dot, gc);
        R_DrawFill32(gx + o1, gy + o1, dot, dot, gc);
    }

    R_ClearColor();
    R_SetAlpha(1.0f);
}

/* ========================================================================= */
/*  Input                                                                    */
/* ========================================================================= */

bool CB_IsActive(void)
{
    return cb_visible;
}

/* Q2PRO-X 2026-05-15 — input-focus guard for the cvar browser.
 *
 * The browser stays visible behind the console/chat (cb_console_on_top
 * is set by `cb_action_execute()` so the console is rendered on top).
 * While the console / chat owns the keyboard, *no* keyboard or text
 * input should mutate `cb_search_buf`.  Returns false in those states,
 * which the three input entry points (CB_KeyEvent for keyboard
 * destinations, CB_CharEvent, CB_TextEvent) use to early-return so
 * upstream routing in keys.c keeps the keys flowing to the console /
 * chat prompt.
 *
 * Mouse routing is intentionally not gated here — the browser still
 * needs WM_MOUSE* events for drag-resize / close-button / favourite
 * marker cleanup, and the existing CB_KeyEvent handles mouse-up
 * release even when this returns false (see CB_KeyEvent body). */
static bool cb_accepts_text_input(void)
{
    return cb_visible && !(cls.key_dest & (KEY_CONSOLE | KEY_MESSAGE));
}

static void cb_clamp_scroll(void)
{
    if (cb_selected < 0) cb_selected = 0;
    if (cb_selected >= cb_num_sorted) cb_selected = cb_num_sorted - 1;
    if (cb_selected < 0) { cb_scroll = 0; return; }

    if (cb_selected < cb_scroll) cb_scroll = cb_selected;
    if (cb_selected >= cb_scroll + cb_visible_rows)
        cb_scroll = cb_selected - cb_visible_rows + 1;
    if (cb_scroll < 0) cb_scroll = 0;
    int max_scroll = cb_num_sorted - cb_visible_rows;
    if (max_scroll < 0) max_scroll = 0;
    if (cb_scroll > max_scroll) cb_scroll = max_scroll;
}

static void cb_paste_search(char *(*func)(void))
{
    char *cbd, *s;

    if (!func || !cb_visible) {
        return;
    }

    cbd = func();
    if (!cbd) {
        return;
    }

    /* Q2PRO-X 2026-04-28 review tail: append clipboard data as whole
     * UTF-8 codepoints only — never store half a Cyrillic character
     * when the buffer cap is reached.  Validate the lead byte's
     * sequence length, require all continuation bytes to be present
     * AND well-formed (0x80..0xBF), and only commit the full
     * sequence atomically.  Tab/newline collapse to space; other
     * ASCII controls are dropped; malformed UTF-8 is dropped one
     * byte at a time so the field never holds an invalid sequence. */
    s = cbd;
    while (*s && cb_search_len < CB_MAX_SEARCH - 1) {
        uint8_t lead = (uint8_t)*s;

        if (lead == '\n' || lead == '\r' || lead == '\t') {
            cb_search_buf[cb_search_len++] = ' ';
            s++;
            continue;
        }
        if (lead < 0x20) {
            s++;                            /* drop other ASCII controls */
            continue;
        }
        if (lead < 0x80) {
            cb_search_buf[cb_search_len++] = (char)lead;
            s++;
            continue;
        }

        /* Multi-byte UTF-8: figure out the full sequence length and
         * verify every continuation byte before committing. */
        int seq;
        if      ((lead & 0xE0) == 0xC0) seq = 2;
        else if ((lead & 0xF0) == 0xE0) seq = 3;
        else if ((lead & 0xF8) == 0xF0) seq = 4;
        else                            { s++; continue; }    /* invalid lead */

        bool ok = true;
        for (int i = 1; i < seq; i++) {
            uint8_t c = (uint8_t)s[i];
            if (c == 0 || (c & 0xC0) != 0x80) { ok = false; break; }
        }
        if (!ok) { s++; continue; }

        if (cb_search_len + seq >= CB_MAX_SEARCH)
            break;                          /* whole codepoint won't fit */

        memcpy(cb_search_buf + cb_search_len, s, seq);
        cb_search_len += seq;
        s             += seq;
    }

    cb_search_buf[cb_search_len] = '\0';
    cb_rebuild_sorted();
    Z_Free(cbd);
}

static void CB_Open(void)
{
    if (!cb_entries_built)
        cb_build_entries();

    /* Q2PRO-X 2026-04-26: restore last opened tab when remember is on
     * (default).  Decoupled from db_view_kind_t integer values via the
     * stable string name in cl_cvar_browser_last_tab.  Unknown strings
     * fall back to All. */
    if (cb_remember_tab_cvar && cb_remember_tab_cvar->integer) {
        const char *raw = cb_last_tab_cvar ? cb_last_tab_cvar->string : "all";
        cb_view_kind_t k;
        if (cb_view_from_name(raw, &k))
            cb_view_kind = k;
        else
            cb_view_kind = CB_VIEW_ALL;
    } else {
        cb_view_kind = CB_VIEW_ALL;
    }
    cb_rebuild_sorted();

    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
            UI_OpenMenu(UIMENU_MAIN);
        } else {
            Con_Close(true);
        }
    }
    cb_visible = true;
    IN_Activate();
}

static void CB_Close(void)
{
    cb_menu_pick              = NULL;
    cb_visible                = false;
    cb_resizing               = false;
    cb_moving                 = false;
    cb_listpane_resizing      = false;
    cb_listval_resizing       = false;
    cb_list_scroll_dragging   = false;
    cb_detail_scroll_dragging = false;
    cb_search_all_sel         = false;
    cb_clear_selection();
    IN_Activate();
}

void CB_PickForMenu(cb_menu_pick_t selected)
{
    CB_Open();
    cb_menu_pick = selected;
    cb_console_on_top = false;
    cb_search_buf[0] = 0; cb_search_len = 0;
    cb_view_kind = CB_VIEW_ALL;
    cb_selected = -1; cb_scroll = 0;
    cb_rebuild_sorted();
}

void CB_CancelMenuPick(void)
{
    if (cb_menu_pick) CB_Close();
}

static void cb_open_settings_menu(void)
{
    CB_Close();
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("cvar_browser_open\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_cvarbrowser\n");
}

/* Q2PRO-X 2026-04-27: capture browser state before launching a menu
 * triggered by Commands-tab Execute, so the eventual return path
 * (`cvar_browser_resume`) can restore tab + search + selection. */
static void cb_save_resume_state(void)
{
    cb_resume_have   = true;
    cb_resume_view   = cb_view_kind;
    Q_strlcpy(cb_resume_search, cb_search_buf, sizeof(cb_resume_search));
    cb_resume_search[sizeof(cb_resume_search) - 1] = 0;
    const char *id = (cb_selected >= 0 && cb_selected < cb_num_sorted)
                   ? cb_row_stable_id(cb_selected) : "";
    Q_strlcpy(cb_resume_sel_id, id ? id : "", sizeof(cb_resume_sel_id));
    cb_resume_scroll        = cb_scroll;
    cb_resume_detail_scroll = cb_detail_scroll_px;

    /* Language snapshot — see PO bug 4 note next to cb_resume_lang. */
    cvar_t *lc = Cvar_FindVar("cl_console_utf8_ru");
    if (lc) {
        cb_resume_lang      = lc->integer;
        cb_resume_lang_have = true;
    } else {
        cb_resume_lang_have = false;
    }
}

static void cb_apply_resume_state(void)
{
    if (!cb_resume_have)
        return;

    /* Restore language first so subsequent cb_lang_is_ru() calls
     * (used inside cb_rebuild_sorted -> match helpers, and inside
     * cb_row_display_*) see the same view PO had before /video. */
    if (cb_resume_lang_have) {
        cvar_t *lc = Cvar_FindVar("cl_console_utf8_ru");
        if (lc && lc->integer != cb_resume_lang) {
            char buf[8];
            Q_snprintf(buf, sizeof(buf), "%d", cb_resume_lang);
            Cvar_Set("cl_console_utf8_ru", buf);
        }
    }

    cb_view_kind  = cb_resume_view;
    Q_strlcpy(cb_search_buf, cb_resume_search, sizeof(cb_search_buf));
    cb_search_len = (int)strlen(cb_search_buf);
    cb_rebuild_sorted();

    /* Locate the saved id in the rebuilt list. */
    if (cb_resume_sel_id[0]) {
        for (int i = 0; i < cb_num_sorted; i++) {
            const char *id = cb_row_stable_id(i);
            if (id && !Q_stricmp(id, cb_resume_sel_id)) {
                cb_selected = i;
                break;
            }
        }
    }
    cb_scroll           = cb_resume_scroll;
    cb_detail_scroll_px = cb_resume_detail_scroll;
    cb_prev_selected = cb_selected;
    cb_clamp_scroll();

    cb_resume_have      = false;
    cb_resume_lang_have = false;
}

/* Forward decl so CB_Resume_f can reference CB_Open even though the
 * function table sits earlier in the file. CB_Open itself stays
 * `static` (file-local). */
static void CB_Open(void);

static void CB_Resume_f(void)
{
    /* Re-open and immediately overlay the saved state.  Call CB_Open
     * directly (not the toggle) because the caller path is "menu
     * closed, return to browser at the same place" — never an
     * accidental toggle off. */
    CB_Open();
    cb_apply_resume_state();
}

/* Q2PRO-X 2026-04-28 Phase 2: Execute action — primary detail-pane
 * action (button click + Enter / KP_Enter / row double-click).
 *
 * For cvars: opens console with `<cvar_name> ` prefilled.
 * For commands: dispatch by `c->action`:
 *   MENU_RETURN     — save state, close browser, open menu, set
 *                     UI close-return = "cvar_browser_resume", run.
 *   OVERLAY_CLOSE   — close browser, clear UI close-return so the
 *                     other overlay (server browser, demo browser)
 *                     stays visible without re-opening cvar browser.
 *   SELF_NOOP       — log "already here" message; no dispatch.
 *   COMMAND         — plain console command, no menu/no return; the
 *                     browser stays visible.
 */
static void cb_action_execute(void)
{
    if (cb_selected < 0 || cb_selected >= cb_num_sorted)
        return;

    if (cb_menu_pick) {
        const char *name = NULL;
        int kind = 0;
        if (cb_row_is_command(cb_selected)) {
            const q2px_cmdcat_entry_t *n = cb_native_at(cb_selected);
            const q2prox_quick_command_t *q = cb_command_at(cb_selected);
            if (n) { name = n->name; kind = 1; }
            else if (q) { name = q->id; kind = 2; }
        } else {
            const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
            if (e) name = e->name;
        }
        if (!name) return;
        char selected[256]; Q_strlcpy(selected, name, sizeof(selected));
        cb_menu_pick_t callback = cb_menu_pick;
        CB_Close();
        callback(selected, kind);
        return;
    }

    if (cb_row_is_command(cb_selected)) {
        /* Native catalog row: PREFILL_CONSOLE and nothing else.  These
         * commands take arguments, write files, drop connections and quit
         * the game — the Browser opens the console with the name typed in
         * and the user decides what to submit.  The handler is never
         * called from here, no filename is invented and Enter is never
         * pressed for them. */
        const q2px_cmdcat_entry_t *n = cb_native_at(cb_selected);
        if (n) {
            if (n->action != Q2PX_CMDCAT_ACTION_PREFILL_CONSOLE)
                return;
            /* No resume snapshot: the browser is NOT closed here, the
             * console just renders above it, so selection, search, collapse
             * and scroll are simply still there when the console drops —
             * exactly like the cvar prefill path. */
            char nbuf[160];
            Q_snprintf(nbuf, sizeof(nbuf), "%s ", n->name);
            cb_console_on_top = true;
            Q2PROX_ConsoleOpenWithText(nbuf);
            return;
        }

        const q2prox_quick_command_t *c = cb_command_at(cb_selected);
        if (!c) return;

        switch (c->action) {
        case Q2PROX_QCMD_ACTION_SELF_NOOP:
            /* "Already at target" — no command dispatch. */
            Com_Printf(cb_lang_is_ru()
                       ? "[cvar_browser] уже здесь.\n"
                       : "[cvar_browser] already at target.\n");
            return;

        case Q2PROX_QCMD_ACTION_MENU_RETURN: {
            const char *cmd = (c->browser_action && *c->browser_action)
                            ? c->browser_action
                            : c->console_action;
            if (!cmd || !*cmd) return;
            cb_save_resume_state();
            CB_Close();
            UI_OpenMenu(UIMENU_NONE);
            UI_SetCloseReturnCommand("cvar_browser_resume\n");
            Cbuf_AddText(&cmd_buffer, cmd);
            Cbuf_AddText(&cmd_buffer, "\n");
            return;
        }

        case Q2PROX_QCMD_ACTION_OVERLAY_CLOSE: {
            const char *cmd = (c->browser_action && *c->browser_action)
                            ? c->browser_action
                            : c->console_action;
            if (!cmd || !*cmd) return;
            /* Close the cvar browser FIRST so the dispatched overlay
             * (e.g. server browser, demo browser) doesn't end up
             * stacked under it.  Clear UI close-return so the user
             * isn't bounced back into the cvar browser when the
             * other overlay closes — they explicitly navigated away. */
            CB_Close();
            UI_ClearCloseReturnCommand();
            Cbuf_AddText(&cmd_buffer, cmd);
            Cbuf_AddText(&cmd_buffer, "\n");
            return;
        }

        case Q2PROX_QCMD_ACTION_COMMAND:
        default: {
            const char *cmd = (c->browser_action && *c->browser_action)
                            ? c->browser_action
                            : c->console_action;
            if (!cmd || !*cmd) return;
            Cbuf_AddText(&cmd_buffer, cmd);
            Cbuf_AddText(&cmd_buffer, "\n");
            return;
        }
        }
    }

    /* Cvar row: prefill the console prompt with `<name> ` and
     * raise the console above the browser (cb_console_on_top
     * gate). The user types a value, presses Enter to set, or Esc
     * to keep the cvar unchanged. The browser stays visible behind. */
    const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
    if (!e || !e->name) return;
    char buf[256];
    Q_snprintf(buf, sizeof(buf), "%s ", e->name);
    cb_console_on_top = true;
    Q2PROX_ConsoleOpenWithText(buf);
}

bool CB_WantsConsoleOnTop(void)
{
    /* Auto-clear when the user has dismissed the console — keeps the
     * normal startup browser-over-console behaviour intact. */
    if (cb_console_on_top && !(cls.key_dest & KEY_CONSOLE))
        cb_console_on_top = false;
    return cb_console_on_top;
}

static void CB_Toggle_f(void)
{
    if (cb_visible) CB_Close(); else CB_Open();
}

static void CB_Open_f(void)
{
    CB_Open();
    if (!Q_stricmp(Cmd_Argv(1), "faq")) {
        cb_search_len = 0;
        cb_search_buf[0] = 0;
        if (cb_view_kind == CB_VIEW_FAQ) cb_rebuild_sorted();
        else cb_set_view(CB_VIEW_FAQ);
    }
}

static void CB_Close_f(void)
{
    CB_Close();
}

bool CB_KeyEvent(int key, bool down)
{
    if (!cb_visible)
        return false;

    /* Q2PRO-X 2026-05-15 (TZ §"input-focus guard"): drop keyboard keys
     * (everything except mouse buttons) when the console or chat owns
     * keyboard input.  Without this guard, hotkeys like Backspace /
     * Tab / Ctrl+A / Ctrl+V — and the printable / default branch
     * below — would mutate `cb_search_buf` while the user is typing
     * into the console, so the filter would silently drift to a
     * garbage value as soon as the console closes.  Returning false
     * routes the keyboard event back through keys.c::Key_Event to the
     * console / chat prompt.  Mouse buttons pass through so drag /
     * resize / favourite-marker clicks still work on top of the
     * cvar list while the console is up. */
    bool key_is_mouse = (key >= K_MOUSE1 && key <= K_MOUSELAST);
    if (!key_is_mouse && !cb_accepts_text_input())
        return false;

    /* Mouse-button release stops resize / move drag cleanly. If a text
     * selection drag was in progress, finalise it now. Returning true
     * prevents the release from leaking to the game. */
    if (!down) {
        if (key == K_MOUSE1) {
            cb_resizing             = false;
            cb_moving               = false;
            cb_listpane_resizing    = false;
            cb_listval_resizing     = false;
            cb_list_scroll_dragging   = false;
            cb_detail_scroll_dragging = false;
            if (cb_sel_active) {
                cb_sel_active = false;
                cb_sel_has    = (cb_sel_anc_frag  != cb_sel_foc_frag
                              || cb_sel_anc_glyph != cb_sel_foc_glyph);
            }
            return true;
        }
        return false;
    }

    switch (key) {
    case K_ESCAPE:
        CB_Close();
        return true;
    case K_ENTER:
    case K_KP_ENTER:
        /* Q2PRO-X 2026-04-27 (TZ §1 P1 Execute): Enter triggers the
         * detail-pane Execute action. For cvars: open console with
         * `<name> ` prefilled. For commands: run the bound action.
         * No-op when nothing is selected. */
        cb_action_execute();
        return true;
    case K_TAB:
        /* Hot substitution: complete search buf with the current
         * selection's full name so the user can keep narrowing or
         * hit Esc to close.  Cvars only — commands have no useful
         * 'name' field for narrowing the search. */
        if (cb_selected >= 0 && cb_selected < cb_num_sorted &&
            !cb_in_commands_view()) {
            const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
            if (e && e->name) {
                Q_strlcpy(cb_search_buf, e->name, sizeof(cb_search_buf));
                cb_search_len = (int)strlen(cb_search_buf);
                cb_rebuild_sorted();
            }
        }
        return true;
    case K_BACKSPACE:
    case K_DEL:
        if (cb_search_all_sel) {
            /* Select-all active — clear the whole field. */
            cb_search_all_sel = false;
            cb_search_len     = 0;
            cb_search_buf[0]  = '\0';
            cb_rebuild_sorted();
        } else if (key == K_BACKSPACE && cb_search_len > 0) {
            /* UTF-8-aware: walk back over continuation bytes (0x80..0xBF)
             * so a single backspace removes a full codepoint, not just
             * the trailing byte of a Cyrillic character. */
            int back = cb_search_len - 1;
            while (back > 0
                   && ((uint8_t)cb_search_buf[back] & 0xC0) == 0x80)
                back--;
            cb_search_len = back;
            cb_search_buf[cb_search_len] = '\0';
            cb_rebuild_sorted();
        } else if (cb_view_kind == CB_VIEW_FAVORITES &&
                   cb_search_len == 0 &&
                   cb_selected >= 0 && cb_selected < cb_num_sorted &&
                   !cb_in_commands_view()) {
            /* Q2PRO-X 2026-04-26: Del/Backspace in Favorites tab with
             * an empty search field removes the focused cvar from
             * favorites.  Search-edit semantics keep priority when
             * search has any text.  Commands view has no favorites
             * support in this batch (TZ §1.3). */
            const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
            if (e && e->name) {
                CBS_SetFavorite(e->name, false);
                int saved = cb_selected;
                cb_rebuild_sorted();
                if (cb_num_sorted > 0) {
                    if (saved >= cb_num_sorted) saved = cb_num_sorted - 1;
                    cb_selected = saved;
                }
                cb_clamp_scroll();
            }
        }
        return true;
    /* Q2PRO-X 2026-04-26: NO plain 'F' favorite hotkey for the cvar
     * browser.  Unlike the demo browser, where the search field has
     * explicit focus state and 'F' is only intercepted when the
     * field is unfocused, the cvar browser's search field is
     * ALWAYS focused (existing design — "every printable key goes
     * straight into the buffer", see comment near CB_CharEvent
     * dispatch).  An F-as-hotkey here would break typing 'f' into
     * search for cvars like fov, fraglimit, freelook — a worse UX
     * regression than missing the hotkey shortcut.  Favorite
     * controls available: row marker click, detail-pane button,
     * Del/Backspace in Favorites tab when search is empty.  PO can
     * add a Ctrl+F or Shift+F variant later if a hotkey becomes
     * necessary. */
    case K_UPARROW:
        cb_selected--;
        /* Q2PRO-X 2026-04-28 Phase 2: skip GROUP rows so arrow keys
         * land on commands only.  Walk further until we hit a COMMAND
         * row or the top of the list. */
        if (cb_is_grouped_view()) {
            while (cb_selected >= 0) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected--;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_DOWNARROW:
        cb_selected++;
        if (cb_is_grouped_view()) {
            while (cb_selected < cb_num_sorted) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected++;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_PGUP:
        cb_selected -= cb_visible_rows;
        if (cb_is_grouped_view()) {
            while (cb_selected >= 0) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected--;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_PGDN:
        cb_selected += cb_visible_rows;
        if (cb_is_grouped_view()) {
            while (cb_selected < cb_num_sorted) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected++;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_HOME:
        cb_selected = 0;
        if (cb_is_grouped_view()) {
            while (cb_selected < cb_num_sorted) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected++;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_END:
        cb_selected = cb_num_sorted - 1;
        if (cb_is_grouped_view()) {
            while (cb_selected >= 0) {
                const cb_cmd_row_t *r = cb_command_row_at(cb_selected);
                if (r && r->type == CB_CMD_ROW_COMMAND) break;
                cb_selected--;
            }
        }
        cb_clamp_scroll();
        return true;
    case K_MWHEELUP:
    case K_MWHEELDOWN: {
        /* Wheel routing by hover target per round-3 §4.3:
         * over the detail pane → scroll the detail content;
         * otherwise → scroll the left list. Keeps both scroll paths
         * independent so they can't fight. */
        int mx, my;
        cb_get_hud_mouse(&mx, &my);
        bool over_detail = (mx >= cb_detail_x
                         && mx <  cb_detail_x + cb_detail_w
                         && my >= cb_detail_y
                         && my <  cb_detail_y + cb_detail_pane_h);
        if (over_detail) {
            int step = CB_ROW_H * 3;
            if (key == K_MWHEELUP)   cb_detail_scroll_px -= step;
            else                     cb_detail_scroll_px += step;
            /* Final clamp happens in CB_Draw after the measure pass; a
             * rough clamp here keeps the value sane between frames. */
            if (cb_detail_scroll_px < 0) cb_detail_scroll_px = 0;
        } else {
            if (key == K_MWHEELUP) {
                cb_scroll -= 3;
                if (cb_scroll < 0) cb_scroll = 0;
            } else {
                int max_scroll = cb_num_sorted - cb_visible_rows;
                if (max_scroll < 0) max_scroll = 0;
                cb_scroll += 3;
                if (cb_scroll > max_scroll) cb_scroll = max_scroll;
            }
        }
        return true;
    }
    default:
        /* Ctrl+C copy priority:
         *   1. Ctrl+A active on the search field — copy cb_search_buf
         *      (UTF-8 in Phase 2, so Cyrillic queries survive).
         *   2. Detail-pane drag selection present — copy that fragment.
         *   3. Otherwise — copy the full cvar entry blob (legacy default).
         *
         * The first branch is the Phase 2 review-tail follow-up: PO
         * naturally expects Ctrl+A then Ctrl+C in the search field to
         * yield the typed query, especially on the RU layout where
         * retyping the same search elsewhere is annoying. */
        if (key == 'c' && Key_IsDown(K_CTRL)) {
            if (cb_search_all_sel && cb_search_len > 0
                && vid && vid->set_clipboard_data) {
                cb_set_clipboard(cb_search_buf);
            } else if (cb_sel_has) {
                cb_copy_selection_text();
            } else {
                cb_copy_selected();
            }
            return true;
        }
        /* Ctrl+A: mark the whole search field as selected. */
        if (key == 'a' && Key_IsDown(K_CTRL)) {
            if (cb_search_len > 0)
                cb_search_all_sel = true;
            return true;
        }
        /* Ctrl+V: if select-all is active, clear the field first so the
         * pasted text replaces it rather than appending. */
        if (key == 'v' && Key_IsDown(K_CTRL)) {
            if (cb_search_all_sel) {
                cb_search_all_sel = false;
                cb_search_len     = 0;
                cb_search_buf[0]  = '\0';
            }
            if (vid && vid->get_clipboard_data)
                cb_paste_search(vid->get_clipboard_data);
            return true;
        }

        /* Insert printable chars directly from KeyEvent because the
         * game-state bind dispatch in keys.c returns before the char-
         * event path runs (same fix as modhelp / serverbrowser). The
         * search field is always focused while the overlay is open, so
         * every printable key goes straight into the buffer.
         *
         * Q2PRO-X 2026-04-28 Phase 2: skip this scancode-derived synth
         * when the Win32 Unicode text-event path is live — CB_TextEvent
         * is already feeding the search field via Key_TextEvent and we
         * must not double-insert.  Without this guard pressing `a`
         * would land twice (one ASCII byte from synth + one from
         * WM_CHAR). */
#ifdef _WIN32
        extern bool Q2PROX_Win32_TextEventsActive(void);
        if (Q2PROX_Win32_TextEventsActive())
            return true;
#endif
        if (key >= 32 && key < 127) {
            int ch = key;
            if (Key_IsDown(K_SHIFT)) {
                if (ch >= 'a' && ch <= 'z') {
                    ch = ch - 'a' + 'A';
                } else {
                    switch (ch) {
                    case '1': ch = '!'; break; case '2': ch = '@'; break;
                    case '3': ch = '#'; break; case '4': ch = '$'; break;
                    case '5': ch = '%'; break; case '6': ch = '^'; break;
                    case '7': ch = '&'; break; case '8': ch = '*'; break;
                    case '9': ch = '('; break; case '0': ch = ')'; break;
                    case '-': ch = '_'; break; case '=': ch = '+'; break;
                    case '[': ch = '{'; break; case ']': ch = '}'; break;
                    case ';': ch = ':'; break; case '\'': ch = '"'; break;
                    case ',': ch = '<'; break; case '.': ch = '>'; break;
                    case '/': ch = '?'; break; case '\\': ch = '|'; break;
                    case '`': ch = '~'; break;
                    }
                }
            }
            CB_CharEvent(ch);
            return true;
        }
        return true;   /* consume other keys so they don't leak to the game */

    case K_MOUSE1: {
        if (!cb_mouse_inside)
            return true;
        int mx, my;
        cb_get_hud_mouse(&mx, &my);

        /* Every click clears search select-all and any existing text selection
         * (detail pane click re-enables selection below). */
        cb_search_all_sel = false;
        cb_clear_selection();

        if (cb_faq_at(cb_selected) && cb_prev_selected == cb_selected) {
            for (int i = 0; i < cb_faq_hit_count; i++) {
                const cb_faq_hit_t *hit = &cb_faq_hits[i];
                if (mx < hit->left || mx >= hit->right || my < hit->top || my >= hit->bottom) continue;
                if (hit->kind == FAQ_MENU) {
                    cb_save_resume_state();
                    CB_Close();
                    UI_OpenMenu(UIMENU_NONE);
                    UI_SetCloseReturnCommand("cvar_browser_resume\n");
                    Cbuf_AddText(&cmd_buffer, va("pushmenu %s\n", hit->name));
                } else {
                    const char *label = cb_faq_link_label(hit->kind, hit->name);
                    cb_set_view(CB_VIEW_ALL);
                    Q_strlcpy(cb_search_buf, label, sizeof(cb_search_buf));
                    cb_search_len = strlen(cb_search_buf);
                    cb_rebuild_sorted();
                    for (int row = 0; row < cb_num_sorted; row++) {
                        if ((hit->kind == FAQ_CVAR && !cb_entry_at(row)) ||
                            (hit->kind == FAQ_QUICK && !cb_command_at(row)) ||
                            (hit->kind == FAQ_COMMAND && !cb_native_at(row))) continue;
                        if (!Q_stricmp(cb_row_display_name(row), label)) { cb_selected = row; break; }
                    }
                    cb_clamp_scroll();
                }
                return true;
            }
        }
        /* Tab strip click — switch tab. Q2PRO-X 2026-04-26. */
        for (int k = 0; k < CB_VIEW_COUNT; k++) {
            if (cb_tab_w[k] <= 0) continue;
            if (mx >= cb_tab_x[k] && mx < cb_tab_x[k] + cb_tab_w[k]
             && my >= cb_tab_y[k] && my < cb_tab_y[k] + cb_tab_h[k]) {
                cb_set_view((cb_view_kind_t)k);
                return true;
            }
        }

        /* Q2PRO-X 2026-04-27: Detail-pane Execute / Выполнить
         * button click. Same handler as Enter / KP_Enter. */
        if (cb_exec_visible &&
            mx >= cb_exec_x && mx < cb_exec_x + cb_exec_w &&
            my >= cb_exec_y && my < cb_exec_y + cb_exec_h &&
            cb_selected >= 0 && cb_selected < cb_num_sorted) {
            cb_action_execute();
            return true;
        }

        /* Detail-pane favorite button click. */
        if (cb_fav_visible &&
            mx >= cb_fav_x && mx < cb_fav_x + cb_fav_w &&
            my >= cb_fav_y && my < cb_fav_y + cb_fav_h &&
            cb_selected >= 0 && cb_selected < cb_num_sorted) {
            const q2prox_cvar_info_t *e = cb_entry_at(cb_selected);
            if (e && e->name) {
                char saved_name[128] = "";
                Q_strlcpy(saved_name, e->name, sizeof(saved_name));
                int saved_idx = cb_selected;
                CBS_ToggleFavorite(e->name);
                cb_rebuild_sorted();
                cb_restore_selection_by_name(saved_name);
                if (cb_selected < 0 && cb_num_sorted > 0) {
                    if (saved_idx >= cb_num_sorted)
                        saved_idx = cb_num_sorted - 1;
                    cb_selected = saved_idx;
                }
                cb_clamp_scroll();
            }
            return true;
        }

        /* Close button click. */
        if (mx >= cb_close_x && mx < cb_close_x + cb_close_w
         && my >= cb_close_y && my < cb_close_y + cb_close_h) {
            CB_Close();
            return true;
        }

        /* Settings button [gear]. */
        if (mx >= cb_cfg_x && mx < cb_cfg_x + cb_cfg_w
         && my >= cb_cfg_y && my < cb_cfg_y + cb_cfg_h) {
            cb_open_settings_menu();
            return true;
        }

        /* Fullscreen toggle [F] / [W]. */
        if (mx >= cb_fs_x && mx < cb_fs_x + cb_fs_w
         && my >= cb_fs_y && my < cb_fs_y + cb_fs_h) {
            if (cl_cvar_browser_fullscreen)
                Cvar_Set("cl_cvar_browser_fullscreen",
                         cl_cvar_browser_fullscreen->integer ? "0" : "1");
            return true;
        }

        /* Copy button — always full-entry copy regardless of text selection. */
        if (mx >= cb_copy_x && mx < cb_copy_x + cb_copy_w
         && my >= cb_copy_y && my < cb_copy_y + cb_copy_h) {
            cb_copy_selected();
            return true;
        }

        /* En / Ru language buttons — unified with the global Russian
         * display-localization mode (cl_console_utf8_ru) so a click
         * here switches the whole UI coherently, matching the TZ
         * "Russian mode -> Russian UI, English mode -> English UI"
         * contract. Writes through FROM_MENU so scoped autosave
         * picks up the change. Also updates the legacy
         * cl_cvar_browser_lang cvar so user configs that still
         * reference it stay in sync. */
        if (mx >= cb_lang_en_x && mx < cb_lang_en_x + cb_lang_en_w
         && my >= cb_lang_en_y && my < cb_lang_en_y + cb_lang_en_h) {
            Cvar_Set("cl_console_utf8_ru", "0");
            if (cb_lang_cvar) Cvar_SetInteger(cb_lang_cvar, 0, FROM_CODE);
            return true;
        }
        if (mx >= cb_lang_ru_x && mx < cb_lang_ru_x + cb_lang_ru_w
         && my >= cb_lang_ru_y && my < cb_lang_ru_y + cb_lang_ru_h) {
            Cvar_Set("cl_console_utf8_ru", "1");
            if (cb_lang_cvar) Cvar_SetInteger(cb_lang_cvar, 1, FROM_CODE);
            return true;
        }

        /* Title-bar move drag — only when NOT fullscreen.  Dragging
         * a fullscreen window is a no-op anyway. */
        if (!cb_fullscreen_on() &&
            my >= cb_win_y && my < cb_win_y + CB_HEADER_H) {
            cb_moving          = true;
            cb_move_start_mx   = cb_mouse_px;
            cb_move_start_my   = cb_mouse_py;
            cb_move_start_x    = cb_win_x;
            cb_move_start_y    = cb_win_y;
            return true;
        }

        /* Search clear button [x] — clears the search field. */
        if (cb_search_len > 0
         && mx >= cb_srch_clr_x && mx < cb_srch_clr_x + cb_srch_clr_w
         && my >= cb_srch_clr_y && my < cb_srch_clr_y + cb_srch_clr_h) {
            cb_search_len    = 0;
            cb_search_buf[0] = '\0';
            cb_rebuild_sorted();
            return true;
        }

        /* Resize grip — start drag.  Disabled in fullscreen (no
         * window geometry to resize there). */
        if (!cb_fullscreen_on()
         && mx >= cb_grip_x && mx < cb_grip_x + CB_GRIP_SIZE
         && my >= cb_grip_y && my < cb_grip_y + CB_GRIP_SIZE) {
            cb_resizing        = true;
            cb_resize_start_mx = cb_mouse_px;
            cb_resize_start_my = cb_mouse_py;
            cb_resize_start_w  = cb_win_w;
            cb_resize_start_h  = cb_win_h;
            return true;
        }

        /* Inner NAME | VALUE splitter inside the list pane —
         * checked BEFORE the outer list/detail splitter so the
         * inner edge gets priority when both happen to be near
         * each other.  Hit zone is the vertical separator at
         * `cb_list_value_x - 1`. */
        {
            int split_x   = cb_list_value_x - 1;
            int split_hit = max(3, CB_PAD / 2 + 1);
            if (mx >= split_x - split_hit && mx <= split_x + split_hit &&
                my >= cb_list_y && my <  cb_list_y + cb_list_h) {
                cb_listval_resizing          = true;
                cb_listval_resize_start_mx   = mx;
                cb_listval_resize_start_w    = cb_list_value_w;
                return true;
            }
        }

        /* List / detail splitter — vertical strip between the two
         * panes.  Hit zone widened a few pixels each side of the
         * exact column edge so it's easy to grab. */
        {
            int split_x   = cb_list_x + cb_list_w;
            int split_hit = max(3, CB_PAD);
            if (mx >= split_x - split_hit && mx <= split_x + split_hit &&
                my >= cb_list_y && my <  cb_list_y + cb_list_h) {
                cb_listpane_resizing            = true;
                cb_listpane_resize_start_mx     = mx;
                cb_listpane_resize_start_w      = cb_list_w;
                return true;
            }
        }

        /* 2026-04-26: list scrollbar drag — scroll-to-position, same
         * semantics as serverbrowser.c.  Click anywhere in the lane
         * jumps the thumb to that position; subsequent motion (in
         * CB_MouseEvent) keeps it under the cursor.  Checked before
         * the detail-pane / row hit-tests so the lane wins. */
        if (cb_list_scroll_track_h > 0 && cb_num_sorted > cb_visible_rows) {
            int sbx = cb_list_x + cb_list_w - CB_SCROLLBAR_W;
            if (mx >= sbx && mx < sbx + CB_SCROLLBAR_W
             && my >= cb_list_scroll_track_y
             && my <  cb_list_scroll_track_y + cb_list_scroll_track_h) {
                cb_list_scroll_dragging = true;
                int rel = my - cb_list_scroll_track_y;
                int max_scroll = cb_num_sorted - cb_visible_rows;
                cb_scroll = rel * max_scroll / cb_list_scroll_track_h;
                if (cb_scroll < 0) cb_scroll = 0;
                if (cb_scroll > max_scroll) cb_scroll = max_scroll;
                return true;
            }
        }

        /* 2026-04-26: detail-pane scrollbar drag. */
        if (cb_detail_scroll_track_h > 0) {
            int sbx = cb_detail_x + cb_detail_w - CB_SCROLLBAR_W;
            if (mx >= sbx && mx < sbx + CB_SCROLLBAR_W
             && my >= cb_detail_scroll_track_y
             && my <  cb_detail_scroll_track_y + cb_detail_scroll_track_h) {
                int max_scroll = cb_detail_content_h + 2 * CB_PAD
                               - cb_detail_pane_h;
                if (max_scroll > 0) {
                    cb_detail_scroll_dragging = true;
                    int rel = my - cb_detail_scroll_track_y;
                    cb_detail_scroll_px = rel * max_scroll
                                        / cb_detail_scroll_track_h;
                    if (cb_detail_scroll_px < 0) cb_detail_scroll_px = 0;
                    if (cb_detail_scroll_px > max_scroll)
                        cb_detail_scroll_px = max_scroll;
                }
                return true;
            }
        }

        /* Detail pane — begin text selection drag. */
        if (mx >= cb_detail_x && mx < cb_detail_x + cb_detail_w
         && my >= cb_detail_y && my < cb_detail_y + cb_detail_pane_h) {
            int frag, glyph;
            if (cb_hit_frag(mx, my, &frag, &glyph)) {
                cb_sel_active    = true;
                cb_sel_has       = false;
                cb_sel_anc_frag  = frag;
                cb_sel_anc_glyph = glyph;
                cb_sel_foc_frag  = frag;
                cb_sel_foc_glyph = glyph;
            }
            return true;
        }

        /* Row click — handle favorite-marker hit before the generic
         * row select.  Marker rect is the second glyph cell (after
         * the source dot) of each row. */
        if (mx >= cb_list_x && mx < cb_list_x + cb_list_w
         && my >= cb_list_y && my < cb_list_y + cb_list_h) {
            int r = (my - cb_list_y) / CB_ROW_H;
            int idx = cb_scroll + r;
            if (idx >= 0 && idx < cb_num_sorted) {
                int marker_x = cb_list_x + CB_FONT_W + 2;
                int marker_w = CB_FONT_W;
                /* Q2PRO-X 2026-04-26: marker click toggles favorite for the
                 * clicked row.  Also moves selection to that row so the detail
                 * pane follows the user's intent.  Commands view has no
                 * favorites — fall through to the generic row-select path.
                 *
                 * Q2PRO-X 2026-07-21 (Bugs/94): the marker rect is the 2nd glyph
                 * cell, which overlaps the '+' of a grouped view's `[+]`/`[-]`
                 * caret.  On a GROUP row cb_entry_at() is NULL (no favorite to
                 * toggle) — this branch MUST NOT consume the click, or the group
                 * would never collapse/expand (the Debug-tab caret dead-zone).
                 * Require a real cvar entry so GROUP-row clicks fall through to
                 * the collapse toggle below. */
                const q2prox_cvar_info_t *marker_e = cb_entry_at(idx);
                if (mx >= marker_x && mx < marker_x + marker_w &&
                    !cb_in_commands_view() && marker_e && marker_e->name) {
                    char saved_name[128] = "";
                    Q_strlcpy(saved_name, marker_e->name, sizeof(saved_name));
                    CBS_ToggleFavorite(marker_e->name);
                    cb_selected = idx;
                    cb_rebuild_sorted();
                    cb_restore_selection_by_name(saved_name);
                    if (cb_selected < 0 && cb_num_sorted > 0) {
                        int s = idx;
                        if (s >= cb_num_sorted) s = cb_num_sorted - 1;
                        cb_selected = s;
                    }
                    cb_clamp_scroll();
                    return true;
                }
                /* Q2PRO-X 2026-04-28 Phase 2: clicking a GROUP row
                 * toggles its collapse state. Selection is unchanged
                 * (it stays on whichever COMMAND was previously
                 * selected; cb_rebuild_sorted_commands restores by id
                 * if the row is still visible). */
                if (cb_is_grouped_view()) {
                    const cb_cmd_row_t *crow = cb_command_row_at(idx);
                    if (crow && crow->type == CB_CMD_ROW_GROUP) {
                        if (cb_view_kind == CB_VIEW_FAQ) {
                            if (!cb_search_len) cb_faq_collapsed[crow->data] = !cb_faq_collapsed[crow->data];
                        } else if (cb_in_debug_view())
                            cb_dbg_group_collapsed[crow->data] =
                                !cb_dbg_group_collapsed[crow->data];
                        else if (crow->provider == CB_CMD_PROV_NATIVE)
                            cb_native_group_collapsed[crow->data] =
                                !cb_native_group_collapsed[crow->data];
                        else
                            cb_cmd_group_collapsed[crow->data] =
                                !cb_cmd_group_collapsed[crow->data];
                        cb_rebuild_sorted();
                        cb_clamp_scroll();
                        return true;
                    }
                }
                /* Q2PRO-X 2026-04-27: double-click on a list row
                 * triggers Execute (same as Enter / button click).
                 * Threshold = 350 ms; same row required; works for
                 * cvar AND command rows. */
                static unsigned cb_last_click_time;
                static int      cb_last_click_idx = -1;
                unsigned now = cls.realtime;
                bool dbl = (cb_last_click_idx == idx) &&
                           (now - cb_last_click_time < 350);
                cb_last_click_time = now;
                cb_last_click_idx  = idx;
                cb_selected        = idx;
                cb_clamp_scroll();
                if (dbl) {
                    cb_action_execute();
                }
            }
            return true;
        }
        /* Click outside closes. */
        if (mx < cb_win_x || mx >= cb_win_x + cb_win_w
         || my < cb_win_y || my >= cb_win_y + cb_win_h) {
            CB_Close();
            return true;
        }
        return true;  /* consume clicks inside the window */
    }
    }
}

bool CB_CharEvent(int ch)
{
    if (!cb_visible)
        return false;
    /* Q2PRO-X 2026-05-15 (TZ): drop char input when the console or
     * chat is on top of the browser.  keys.c::Char_Event already
     * gates by KEY_CONSOLE/KEY_MENU but historically missed
     * KEY_MESSAGE, and the in-browser guard catches the rest
     * defensively. */
    if (!cb_accepts_text_input())
        return false;
    if (ch < 32 || ch > 126)
        return false;
#ifdef _WIN32
    /* Win32 Unicode WM_CHAR pipeline is the canonical text source when
     * active.  Letting the legacy scancode synth also feed CB_CharEvent
     * would double-insert ASCII (a press of `a` arrives once via
     * Key_TextEvent("a") and again via the synth path).  Drop here. */
    extern bool Q2PROX_Win32_TextEventsActive(void);
    if (Q2PROX_Win32_TextEventsActive())
        return true;
#endif
    if (cb_search_all_sel) {
        /* Select-all active — typed char replaces the entire search text. */
        cb_search_all_sel = false;
        cb_search_buf[0]  = (char)ch;
        cb_search_buf[1]  = '\0';
        cb_search_len     = 1;
        cb_rebuild_sorted();
        return true;
    }
    if (cb_search_len < CB_MAX_SEARCH - 1) {
        cb_search_buf[cb_search_len++] = (char)ch;
        cb_search_buf[cb_search_len] = '\0';
        cb_rebuild_sorted();
    }
    return true;
}

/* Q2PRO-X 2026-04-28 Phase 2: append a UTF-8 codepoint chunk into the
 * cvar browser search field.  Routed from Key_TextEvent when CB is
 * active.  ASCII control bytes (< 0x20) are dropped; everything else
 * (including multi-byte Cyrillic) appends as raw UTF-8 bytes.  Buffer
 * overflow is guarded conservatively: drop the entire chunk if the
 * remaining capacity can't hold it, so we never store half a codepoint. */
void CB_TextEvent(const char *utf8)
{
    if (!cb_visible || !utf8 || !*utf8)
        return;
    /* Q2PRO-X 2026-05-15 (TZ): drop UTF-8 text chunks when the console
     * or chat owns keyboard input.  keys.c::Key_TextEvent already
     * gates this, but the defensive check in here guarantees the
     * cvar browser search buffer can't be mutated from any path
     * that bypasses the dispatch layer (future plumbing changes,
     * non-Windows text-event sources, etc.). */
    if (!cb_accepts_text_input())
        return;

    /* Skip the chunk if the lead byte is an ASCII control. WM_CHAR can
     * deliver these for Backspace / Tab / Enter, but those go through
     * the key-event path; we only want printable text here. */
    uint8_t lead = (uint8_t)utf8[0];
    if (lead < 0x20)
        return;

    size_t n = strlen(utf8);
    if (n == 0 || n > 4)            /* one codepoint at a time */
        return;

    if (cb_search_all_sel) {
        cb_search_all_sel = false;
        cb_search_len     = 0;
        cb_search_buf[0]  = '\0';
    }

    if (cb_search_len + n >= CB_MAX_SEARCH)
        return;                     /* full codepoint would overflow */

    memcpy(cb_search_buf + cb_search_len, utf8, n);
    cb_search_len += (int)n;
    cb_search_buf[cb_search_len] = '\0';
    cb_rebuild_sorted();
}

void CB_MouseEvent(int x, int y)
{
    /* Caller passes raw window-pixel coords (same convention as
     * SB_MouseEvent / MH_MouseEvent — invoked from `src/windows/client.c`
     * on WM_MOUSEMOVE). */
    cb_mouse_px = x;
    cb_mouse_py = y;
    int dummy_cx, dummy_cy;
    cb_mouse_inside = SCR_WindowToContent(x, y, &dummy_cx, &dummy_cy);

    if (!cb_visible)
        return;

    int ws_w = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ws_h = scr_present.height > 0 ? scr_present.height : r_config.height;

    /* Live resize drag — convert raw window-pixel delta to HUD-space
     * delta using the cached scale from the last draw, same arithmetic
     * as serverbrowser.c. Clamp applied here only for the min; max
     * clamp happens in the layout compute so the window never overruns
     * the HUD when the user drags past the edge. */
    if (cb_resizing) {
        if (cb_hud_scale_w <= 0 || ws_w <= 0) return;
        float sx = (float)cb_hud_scale_w / ws_w;
        float sy = (float)cb_hud_scale_h / ws_h;
        int dx = (int)((x - cb_resize_start_mx) * sx);
        int dy = (int)((y - cb_resize_start_my) * sy);
        int nw = cb_resize_start_w + dx;
        int nh = cb_resize_start_h + dy;
        if (nw < CB_MIN_W) nw = CB_MIN_W;
        if (nh < CB_MIN_H) nh = CB_MIN_H;
        cb_user_w = nw;
        cb_user_h = nh;
        return;
    }

    /* Live move drag — mirrors serverbrowser.c. */
    if (cb_moving) {
        if (cb_hud_scale_w <= 0 || ws_w <= 0) return;
        float sx = (float)cb_hud_scale_w / ws_w;
        float sy = (float)cb_hud_scale_h / ws_h;
        cb_user_x = cb_move_start_x + (int)((x - cb_move_start_mx) * sx);
        cb_user_y = cb_move_start_y + (int)((y - cb_move_start_my) * sy);
        return;
    }

    /* Live list/detail splitter drag.  `cb_listpane_resize_start_mx`
     * was stored as HUD-space mx at click time (the hit-test branch
     * compares HUD-space `mx` against `cb_list_x + cb_list_w`), so
     * we compare against the current HUD-space mouse to compute the
     * delta. */
    if (cb_listpane_resizing) {
        int hx_now, hy_now;
        cb_get_hud_mouse(&hx_now, &hy_now);
        int dx = hx_now - cb_listpane_resize_start_mx;
        cb_list_w_override = cb_listpane_resize_start_w + dx;
        return;
    }

    /* Live inner NAME | VALUE splitter drag.  Moving the splitter
     * RIGHT shrinks the value column; moving LEFT grows it. */
    if (cb_listval_resizing) {
        int hx_now, hy_now;
        cb_get_hud_mouse(&hx_now, &hy_now);
        int dx = hx_now - cb_listval_resize_start_mx;
        cb_list_value_w_override = cb_listval_resize_start_w - dx;
        return;
    }

    /* 2026-04-26: scrollbar drag — match server browser semantics.
     * cb_scroll / cb_detail_scroll_px tracks the absolute mouse-y
     * relative to the saved track geometry. */
    if (cb_list_scroll_dragging && cb_list_scroll_track_h > 0
     && cb_num_sorted > cb_visible_rows) {
        int hx, hy;
        cb_get_hud_mouse(&hx, &hy);
        int rel = hy - cb_list_scroll_track_y;
        int max_scroll = cb_num_sorted - cb_visible_rows;
        cb_scroll = rel * max_scroll / cb_list_scroll_track_h;
        if (cb_scroll < 0) cb_scroll = 0;
        if (cb_scroll > max_scroll) cb_scroll = max_scroll;
        return;
    }
    if (cb_detail_scroll_dragging && cb_detail_scroll_track_h > 0) {
        int hx, hy;
        cb_get_hud_mouse(&hx, &hy);
        int max_scroll = cb_detail_content_h + 2 * CB_PAD - cb_detail_pane_h;
        if (max_scroll > 0) {
            int rel = hy - cb_detail_scroll_track_y;
            cb_detail_scroll_px = rel * max_scroll / cb_detail_scroll_track_h;
            if (cb_detail_scroll_px < 0) cb_detail_scroll_px = 0;
            if (cb_detail_scroll_px > max_scroll)
                cb_detail_scroll_px = max_scroll;
        }
        return;
    }

    /* Update detail-pane selection focus while Mouse1 is held. */
    if (cb_sel_active) {
        int hx, hy;
        cb_get_hud_mouse(&hx, &hy);
        int frag, glyph;
        if (cb_hit_frag(hx, hy, &frag, &glyph)) {
            cb_sel_foc_frag  = frag;
            cb_sel_foc_glyph = glyph;
        }
    }
}

/* ========================================================================= */
/*  Init / commands                                                          */
/* ========================================================================= */


/* ========================================================================= */
/*  Q2PRO-X 1.5 — in-binary Commands-tab fixture                             */
/* ========================================================================= */
/*
 * `cvar_browser_fixture` drives the PRODUCTION rebuild, search, selection and
 * Execute paths of the Commands view and asserts what they produced.  A
 * static contract can prove the source says the right thing; only this can
 * prove the built binary does it — that both providers land whole, that
 * `writeconfig` is reachable by an English and a Russian query, that Execute
 * prefills the console with exactly `writeconfig ` and dispatches NOTHING,
 * and that the view follows the command registry when it changes.
 *
 * It is a diagnostic entry point, never part of the user catalog (the static
 * contract refuses any row whose name contains "_fixture").
 */

static int cbf_fail;
static int cbf_ran;

static void cbf_check(bool ok, const char *name, const char *detail)
{
    cbf_ran++;
    if (!ok) cbf_fail++;
    Com_Printf("[CBFIX] %-4s %-46s %s\n", ok ? "PASS" : "FAIL", name,
               detail ? detail : "");
}

/* Count the leaves of one provider currently in the row table. */
static int cbf_leaves(cb_cmd_provider_t prov)
{
    int n = 0;
    for (int i = 0; i < cb_cmd_rows_count; i++)
        if (cb_cmd_rows[i].type == CB_CMD_ROW_COMMAND
         && cb_cmd_rows[i].provider == prov)
            n++;
    return n;
}

/* Row index of a native leaf by canonical name, or -1. */
static int cbf_find_native(const char *name)
{
    for (int i = 0; i < cb_cmd_rows_count; i++) {
        const q2px_cmdcat_entry_t *e = cb_native_at(i);
        if (e && !strcmp(e->name, name)) return i;
    }
    return -1;
}

/* Row index of a quick leaf by stable id, or -1. */
static int cbf_find_quick(const char *id)
{
    for (int i = 0; i < cb_cmd_rows_count; i++) {
        const q2prox_quick_command_t *c = cb_command_at(i);
        if (c && c->id && !strcmp(c->id, id)) return i;
    }
    return -1;
}

static void cbf_set_search(const char *q)
{
    Q_strlcpy(cb_search_buf, q ? q : "", sizeof(cb_search_buf));
    cb_search_len = (int)strlen(cb_search_buf);
    cb_rebuild_sorted();
}

#include "cvar_browser_faq_fixture.inc"

static void CB_Fixture_f(void)
{
    if (!strcmp(Cmd_Argv(1), "faq")) {
        if (S_QualificationFixtures() && Cmd_From() != FROM_STUFFTEXT) cbf_faq();
        return;
    }
    char detail[256];

    cbf_fail = 0;
    cbf_ran = 0;

    /* Save everything the fixture is about to disturb. */
    bool  saved_visible = cb_visible;
    cb_view_kind_t saved_view = cb_view_kind;
    char  saved_search[CB_MAX_SEARCH];
    Q_strlcpy(saved_search, cb_search_buf, sizeof(saved_search));
    bool  saved_quick_collapse[Q2PROX_QCMD_GROUP_COUNT];
    bool  saved_native_collapse[Q2PX_CMDCAT_GROUP_COUNT];
    memcpy(saved_quick_collapse, cb_cmd_group_collapsed, sizeof(saved_quick_collapse));
    memcpy(saved_native_collapse, cb_native_group_collapsed, sizeof(saved_native_collapse));

    if (!cb_entries_built) cb_build_entries();
    cb_view_kind = CB_VIEW_COMMANDS;
    memset(cb_cmd_group_collapsed, 0, sizeof(cb_cmd_group_collapsed));
    memset(cb_native_group_collapsed, 0, sizeof(cb_native_group_collapsed));

    const int quick_total  = Q2PROX_QuickCommand_Count();
    const int native_total = CBR_CommandCount();

    Com_Printf("[CBFIX] ---- Cvar Browser command catalog fixture ----\n");

    /* --- 1. both providers land whole: zero truncation --------------- */
    cbf_set_search("");
    int q_leaves = cbf_leaves(CB_CMD_PROV_QUICK);
    int n_leaves = cbf_leaves(CB_CMD_PROV_NATIVE);
    Q_snprintf(detail, sizeof(detail), "quick %d/%d, native %d/%d",
               q_leaves, quick_total, n_leaves, native_total);
    cbf_check(q_leaves == quick_total && n_leaves == native_total,
              "unfiltered view holds every row of both providers", detail);

    Q_snprintf(detail, sizeof(detail), "footer %d / %d",
               cb_cmd_leaf_shown, cb_cmd_leaf_total);
    cbf_check(cb_cmd_leaf_shown == quick_total + native_total
           && cb_cmd_leaf_total == quick_total + native_total,
              "footer counts leaves, not rows or cvars", detail);

    /* the 12 AVFX quick commands the old member_idx[64] silently dropped */
    {
        static const char *const tail[] = {
            "avfx_volfog_lighting", "avfx_volclouds", "avfx_volclouds_shape",
            "avfx_volclouds_detail", "avfx_volclouds_lighting",
            "avfx_volclouds_layers", "avfx_cloud_layer1", "avfx_cloud_layer2",
            "avfx_cloud_layer3", "avfx_flashlight", "avfx_flashlight_shadows",
            "avfx_monster_contacts",
        };
        int found = 0;
        for (int i = 0; i < (int)q_countof(tail); i++)
            if (cbf_find_quick(tail[i]) >= 0) found++;
        Q_snprintf(detail, sizeof(detail), "%d/12 present", found);
        cbf_check(found == (int)q_countof(tail),
                  "formerly truncated AVFX tail is reachable", detail);
    }

    /* group headers are not leaves */
    {
        int headers = 0;
        for (int i = 0; i < cb_cmd_rows_count; i++)
            if (cb_cmd_rows[i].type == CB_CMD_ROW_GROUP) headers++;
        Q_snprintf(detail, sizeof(detail), "%d rows = %d leaves + %d headers",
                   cb_cmd_rows_count, q_leaves + n_leaves, headers);
        cbf_check(cb_cmd_rows_count == q_leaves + n_leaves + headers
               && headers > 0,
                  "group headers are rows but never counted as commands", detail);
    }

    /* --- 2. writeconfig is findable in both languages ---------------- */
    {
        static const char *const probes[] = {
            "writeconfig", "конфиг", "сохран", "привяз", "bindings",
        };
        for (int i = 0; i < (int)q_countof(probes); i++) {
            cbf_set_search(probes[i]);
            int row = cbf_find_native("writeconfig");
            Q_snprintf(detail, sizeof(detail), "query \"%s\" -> row %d of %d",
                       probes[i], row, cb_cmd_rows_count);
            cbf_check(row >= 0, "search finds writeconfig", detail);
        }
    }

    /* --- 3. selection resolves to the native type and exact metadata -- */
    cbf_set_search("writeconfig");
    int wc_row = cbf_find_native("writeconfig");
    if (wc_row < 0) {
        cbf_check(false, "writeconfig row available for the remaining cases", "");
    } else {
        cb_selected = wc_row;
        const q2px_cmdcat_entry_t *e = cb_native_at(wc_row);
        cbf_check(e != NULL && cb_command_at(wc_row) == NULL,
                  "selected row is native and not a quick shortcut", e ? e->id : "");
        cbf_check(e && e->action == Q2PX_CMDCAT_ACTION_PREFILL_CONSOLE,
                  "native row action is PREFILL_CONSOLE", "");
        cbf_check(e && e->risk == Q2PX_CMDCAT_RISK_WRITES_FILE,
                  "writeconfig is badged as writing a file", "");
        cbf_check(e && !strcmp(e->syntax,
                  "writeconfig [-a|--aliases] [-b|--bindings] [-c|--cvars] "
                  "[-m|--modified] <filename>"),
                  "writeconfig syntax matches the handler", e ? e->syntax : "");
        cbf_check(e && Q2PX_CmdCatalog_Available(e),
                  "writeconfig resolves to a live registration", "");
        cbf_check(!strcmp(cb_row_display_name(wc_row), "writeconfig"),
                  "list shows the canonical name with no slash", "");

        /* --- 4. Execute prefills exactly, and dispatches nothing ------ */
        {
            size_t buf_before = cmd_buffer.cursize;
            unsigned gen_before = Q2PX_CmdCatalog_Generation();
            Q2PROX_ConsoleOpenWithText("");     /* known starting state */

            cb_action_execute();

            const char *prompt = Q2PROX_ConsolePromptText();
            Q_snprintf(detail, sizeof(detail), "prompt=\"%s\"",
                       prompt ? prompt : "(null)");
            cbf_check(prompt && !strcmp(prompt, "writeconfig "),
                      "Execute prefills exactly `writeconfig `", detail);

            Q_snprintf(detail, sizeof(detail), "cmd buffer %u -> %u bytes",
                       (unsigned)buf_before, (unsigned)cmd_buffer.cursize);
            cbf_check(cmd_buffer.cursize == buf_before,
                      "Execute queued nothing into the command buffer", detail);
            cbf_check(Q2PX_CmdCatalog_Generation() == gen_before,
                      "Execute did not run anything that touches the registry", "");
            cbf_check(cb_console_on_top,
                      "the console is raised above the browser", "");
        }

        /* --- 5. browser state survives the console --------------------- */
        {
            int    sel_before = cb_selected;
            char   id_before[160];
            Q_strlcpy(id_before, cb_row_stable_id(cb_selected), sizeof(id_before));
            int    scroll_before = cb_scroll;
            int    rows_before = cb_cmd_rows_count;
            char   search_before[CB_MAX_SEARCH];
            Q_strlcpy(search_before, cb_search_buf, sizeof(search_before));

            /* what happens when the user drops the console again */
            cls.key_dest &= ~KEY_CONSOLE;
            (void)CB_WantsConsoleOnTop();

            Q_snprintf(detail, sizeof(detail),
                       "sel %d->%d, rows %d->%d, scroll %d->%d, search \"%s\"",
                       sel_before, cb_selected, rows_before, cb_cmd_rows_count,
                       scroll_before, cb_scroll, cb_search_buf);
            cbf_check(cb_selected == sel_before
                   && cb_cmd_rows_count == rows_before
                   && cb_scroll == scroll_before
                   && !strcmp(cb_search_buf, search_before)
                   && !strcmp(cb_row_stable_id(cb_selected), id_before),
                      "selection, rows, scroll and search survive the console",
                      detail);
            cbf_check(!CB_WantsConsoleOnTop(),
                      "console-on-top clears when the console is dismissed", "");
        }
    }

    /* --- 6. the view follows the command registry ---------------------- */
    {
        unsigned gen0 = Q2PX_CmdCatalog_Generation();
        Cmd_AddCommand("_cbfix_tmp", CB_Fixture_f);
        unsigned gen1 = Q2PX_CmdCatalog_Generation();
        Cmd_RemoveCommand("_cbfix_tmp");
        unsigned gen2 = Q2PX_CmdCatalog_Generation();
        Q_snprintf(detail, sizeof(detail), "%u -> %u -> %u", gen0, gen1, gen2);
        cbf_check(gen1 != gen0 && gen2 != gen1,
                  "registering and removing a command bumps the generation",
                  detail);
    }
    {
        /* A catalog row whose command really goes away must SAY it is
         * unavailable, and the cached view must rebuild — without the user
         * reopening the browser or restarting the game.  `lasterror` is used
         * because its registration carries no completer to lose; it is
         * restored through cmdreg_t so function AND completer come back
         * exactly as they were. */
        cbf_set_search("lasterror");
        int row = cbf_find_native("lasterror");
        const q2px_cmdcat_entry_t *e = row >= 0 ? cb_native_at(row) : NULL;
        cbf_check(e && Q2PX_CmdCatalog_Available(e),
                  "lasterror starts out available", "");

        cmdreg_t restore[2] = {
            { .name = "lasterror",
              .function = Cmd_FindFunction("lasterror"),
              .completer = Cmd_FindCompleter("lasterror") },
            { NULL }
        };
        unsigned gen_before = cb_cmd_generation;
        Cmd_RemoveCommand("lasterror");

        cbf_check(e && !Q2PX_CmdCatalog_Available(e),
                  "a deregistered command reports unavailable at once", "");
        cbf_check(cb_cmd_generation != Q2PX_CmdCatalog_Generation(),
                  "the cached view is now stale and will rebuild", "");
        /* Through the production seam, not by hand: rebuilding here directly
         * would pass whether or not anything in the client ever notices. */
        cb_ensure_command_view_fresh_();
        cbf_check(cb_cmd_generation == Q2PX_CmdCatalog_Generation(),
                  "the production path rebuilt it without being asked twice", "");
        row = cbf_find_native("lasterror");
        const char *shown = row >= 0 ? cb_row_display_value(row) : "";
        /* The list text is localized, so compare against the string this
         * language actually renders, from the same single owner the
         * renderer reads - not against a hardcoded English fragment
         * that would fail on a Russian client for the wrong reason. */
        cbf_check(row >= 0 && !strcmp(shown, cb_unavailable_text()),
                  "the rebuilt row states it is unavailable", shown);

        Cmd_Register(restore);
        cb_rebuild_sorted();
        row = cbf_find_native("lasterror");
        e = row >= 0 ? cb_native_at(row) : NULL;
        cbf_check(e && Q2PX_CmdCatalog_Available(e)
               && Cmd_FindFunction("lasterror") == restore[0].function,
                  "re-registering restores the row and the handler", "");
        (void)gen_before;
    }

    /* --- 7. quick-command semantics are unchanged ---------------------- */
    {
        cbf_set_search("");
        int row = cbf_find_quick("video");
        const q2prox_quick_command_t *c = row >= 0 ? cb_command_at(row) : NULL;
        cbf_check(c != NULL && cb_native_at(row) == NULL,
                  "a quick row is still a quick row", c ? c->en_primary : "");
        cbf_check(c && c->action == Q2PROX_QCMD_ACTION_MENU_RETURN
               && c->console_action && !strcmp(c->console_action,
                                               "pushmenu q2prox_video"),
                  "the quick row keeps its menu-return dispatch", "");
        cbf_check(c && c->en_primary && c->en_primary[0] == '/',
                  "quick rows still display with their slash", "");
    }

    /* Restore. */
    cb_view_kind = saved_view;
    Q_strlcpy(cb_search_buf, saved_search, sizeof(cb_search_buf));
    cb_search_len = (int)strlen(cb_search_buf);
    memcpy(cb_cmd_group_collapsed, saved_quick_collapse, sizeof(saved_quick_collapse));
    memcpy(cb_native_group_collapsed, saved_native_collapse, sizeof(saved_native_collapse));
    cb_console_on_top = false;
    cb_visible = saved_visible;
    cb_rebuild_sorted();

    Com_Printf("[CBFIX] RESULT %s  (%d checks, %d failed)\n",
               cbf_fail ? "FAIL" : "PASS", cbf_ran, cbf_fail);
}

/* ------------------------------------------------------------------------ *
 * AVFX documentation reachability audit (Codex P0 2026-08-23).
 *
 * The static gate (tools/check_avfx_cvar_info_truth.py) proves the TABLES are
 * complete.  This proves the same thing IN THE BINARY, through the exact paths
 * a user has: the merged browser index, the browser's own search, and the
 * console dispatcher.  It exists so "all 96 repaired entries are reachable"
 * is a measured claim instead of 96 manual clicks.
 *
 * Diagnostic entry point, never a catalog row (the static catalog contract
 * refuses any row whose name contains "_fixture"/"_audit").
 * ------------------------------------------------------------------------ */
static bool cb_is_avfx_name(const char *n)
{
    return n && (!strcmp(n, "cl_avfx")
              || !strncmp(n, "cl_avfx_", 8)
              || !strncmp(n, "cl_avfxgen_", 11)
              || !strncmp(n, "cl_sp_avfx_", 11)
              || !strncmp(n, "cl_sp_monster_avfx_", 19));
}

static const q2prox_cvar_info_t *cb_index_lookup(const char *name)
{
    for (int i = 0; i < cb_entries_count; i++)
        if (!strcmp(cb_entries[i]->name, name))
            return cb_entries[i];
    return NULL;
}

static bool cb_search_finds(const char *name)
{
    cbf_set_search(name);
    for (int i = 0; i < cb_num_sorted; i++)
        if (cb_entry_at(i) && !strcmp(cb_entry_at(i)->name, name))
            return true;
    return false;
}

static bool cb_nonempty(const char *s)
{
    return s && s[0];
}

static void CB_AvfxDocAudit_f(void)
{
    bool saved_visible = cb_visible;
    cb_view_kind_t saved_view = cb_view_kind;
    char saved_search[CB_MAX_SEARCH];
    Q_strlcpy(saved_search, cb_search_buf, sizeof(saved_search));

    if (!cb_entries_built)
        cb_build_entries();
    cb_view_kind = CB_VIEW_ALL;

    int registered = 0, indexed = 0, searchable = 0, console_ok = 0;
    int bilingual = 0, values_ok = 0, undocumented = 0;

    for (cvar_t *var = cvar_vars; var; var = var->next) {
        if (!cb_is_avfx_name(var->name))
            continue;
        registered++;
        const q2prox_cvar_info_t *e = cb_index_lookup(var->name);
        if (!e) {
            undocumented++;
            Com_Printf("[AVFXDOC] UNDOCUMENTED %s\n", var->name);
            continue;
        }
        indexed++;
        if (cb_search_finds(var->name))
            searchable++;
        else
            Com_Printf("[AVFXDOC] NOT-SEARCHABLE %s\n", var->name);
        const q2prox_cvar_info_t *c = Q2PROX_CvarInfo_Find(var->name);
        if (c == e)
            console_ok++;
        else
            Com_Printf("[AVFXDOC] CONSOLE-MISMATCH %s\n", var->name);
        if (cb_nonempty(e->desc) && cb_nonempty(e->desc_ru))
            bilingual++;
        else
            Com_Printf("[AVFXDOC] NOT-BILINGUAL %s\n", var->name);
        if (cb_nonempty(e->values) && cb_nonempty(e->values_ru))
            values_ok++;
        else
            Com_Printf("[AVFXDOC] NO-VALUES %s\n", var->name);
    }

    /* The other direction: an AVFX row the browser would draw for a cvar that
     * this client never registered.  The static gate calls that stale; here it
     * is measured against the live registry instead of against a manifest. */
    int rows = 0, unregistered = 0;
    for (int i = 0; i < cb_entries_count; i++) {
        if (!cb_is_avfx_name(cb_entries[i]->name))
            continue;
        rows++;
        if (!Cvar_FindVar(cb_entries[i]->name)) {
            unregistered++;
            Com_Printf("[AVFXDOC] NOT-REGISTERED %s\n", cb_entries[i]->name);
        }
    }

    cb_view_kind = saved_view;
    Q_strlcpy(cb_search_buf, saved_search, sizeof(cb_search_buf));
    cb_search_len = (int)strlen(cb_search_buf);
    cb_visible = saved_visible;
    cb_rebuild_sorted();

    Com_Printf("[AVFXDOC] avfx_rows=%d not_registered_in_this_session=%d\n",
               rows, unregistered);
    const bool pass = (indexed == searchable) && (indexed == console_ok)
                   && (indexed == bilingual) && (indexed == values_ok);
    Com_Printf("[AVFXDOC] registry=%d browser_capacity=%d\n",
               cb_entries_count, cb_entries_capacity);
    Com_Printf("[AVFXDOC] registered=%d indexed=%d searchable=%d console=%d "
               "bilingual=%d values=%d undocumented=%d\n",
               registered, indexed, searchable, console_ok,
               bilingual, values_ok, undocumented);
    Com_Printf("[AVFXDOC] RESULT %s\n", pass ? "PASS" : "FAIL");
}

static const cmdreg_t cb_cmds[] = {
    { "cvar_browser_fixture", CB_Fixture_f },
    { "cvar_browser_avfx_doc_audit", CB_AvfxDocAudit_f },
    { "cvar_help",          CB_Open_f    },
    { "cvar_browser",       CB_Open_f    },
    { "cvar_browser_open",  CB_Open_f    },
    { "cvar_browser_close", CB_Close_f   },
    { "cvar_browser_toggle", CB_Toggle_f },
    /* Q2PRO-X 2026-04-27: re-open + restore tab/search/selection
     * after a quick-command menu closes (UI_SetCloseReturnCommand
     * target).  See cb_save_resume_state / cb_apply_resume_state. */
    { "cvar_browser_resume", CB_Resume_f  },
    { NULL }
};

void CB_Init(void)
{
    cb_alpha_cvar = Cvar_Get("cl_cvar_browser_alpha", "0.92",
                             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cb_scale_cvar = Cvar_Get("cl_cvar_browser_scale", "1",
                             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Browser UI language: 0 = English (default), 1 = Russian. Archived
     * globally so the user's choice survives restart. Browser-local —
     * console inline cvar info path does not consult this cvar. */
    cb_lang_cvar  = Cvar_Get("cl_cvar_browser_lang",  "0",
                             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Fullscreen mode for the cvar browser, mirroring the demo
     * browser's `cl_demo_browser_fullscreen`. */
    cl_cvar_browser_fullscreen = Cvar_Get("cl_cvar_browser_fullscreen", "0",
                                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-04-26: tab persistence cvars. Stored as a stable
     * string name so future enum reorders don't misroute saved configs.
     * Unknown stored strings fall back to "all". */
    cb_remember_tab_cvar = Cvar_Get("cl_cvar_browser_remember_tab", "1",
                                    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cb_last_tab_cvar     = Cvar_Get("cl_cvar_browser_last_tab", "all",
                                    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cmd_Register(cb_cmds);

    /* Sidecar user state (favorites). Lazy-loads on first query. */
    CBS_Init();
}

static bool cb_fullscreen_on(void)
{
    return cl_cvar_browser_fullscreen
        && cl_cvar_browser_fullscreen->integer != 0;
}
