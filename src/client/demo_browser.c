/*
 * Q2PRO-X modern demo browser overlay.
 *
 * Sibling of `serverbrowser.c` and `cvar_browser.c`; shares the same
 * integration surface (DB_Init / DB_Draw / DB_IsActive / DB_KeyEvent /
 * DB_CharEvent / DB_MouseEvent) wired into screen.c, main.c, keys.c,
 * input.c and windows/client.c. Reads its data from the central demo
 * index (`demo_index.{c,h}`); never parses demos itself.
 *
 * Phase-1 scope per architect decisions in
 * `MD/answers/undated/answer_questions_demo_browser_demo_player_phase1_architecture.md`:
 *
 *   - list + detail layout, keyboard + mouse, drag-to-move,
 *     drag-to-resize, persistent geometry via global Q2PRO-X cvars.
 *   - combined search: keyed terms (`map:q2dm1 player:whois
 *     mod:opentdm type:mvd2`) + free-text substring fallback.
 *   - `demo` command handoff for playback (browser does not embed
 *     player logic — full decoupling per Q6).
 *   - legacy `menu_demos` preserved (we never touch it).
 *   - favorites / recent / resume: NOT in this landing (separate
 *     sidecar file, Phase 2+ polish).
 *
 * UI conventions follow cvar_browser for consistency:
 *   own background alpha via `cl_demo_browser_alpha`,
 *   own text scale via `cl_demo_browser_scale`,
 *   OLED UI-protection participation via SCR_OledGetUiAlpha(),
 *   pillarbox workspace via SCR_WindowToContent translation.
 */

#include "menu_colors.h"
#include "client.h"
#include "ui/ui.h"
#include "server/server.h"        /* MVD_IsDemoPlaying — pause on close */
#include "demo_browser.h"
#include "demo_browser_state.h"
#include "demo_index.h"
#include "demo_playlist.h"
#include "scr_oled.h"
#include "interface_font.h"

/* ------------------------------------------------------------------ */
/* Constants and tunables                                              */
/* ------------------------------------------------------------------ */

#define DB_BASE_FONT_W       8
#define DB_BASE_FONT_H       8
#define DB_BASE_ROW_PAD      4
#define DB_BASE_HEADER_PAD   6
#define DB_BASE_SEARCH_PAD   6
#define DB_BASE_PAD          6
#define DB_BASE_GRIP_SIZE    12
#define DB_BASE_MIN_W        520
#define DB_BASE_MIN_H        300

#define DB_MAX_SEARCH        128
#define DB_POS_DEFAULT       INT_MIN
#define DB_MAX_FREE_TERMS    8
#define DB_MAX_KEY_TERMS     8
#define DB_MAX_KEY_VALS      8
#define DB_MAX_KEY_VAL_LEN   64
#define DB_MAX_FREE_LEN      64

/* ------------------------------------------------------------------ */
/* Scaled metrics (populated from cl_demo_browser_scale per draw)      */
/* ------------------------------------------------------------------ */

static int db_font_w   = DB_BASE_FONT_W;
static int db_font_h   = DB_BASE_FONT_H;
/* Q2PRO-X 2026-04-28: per-glyph horizontal advance in the demo
 * browser's cell-based renderer.  Iskra source glyphs sit centered
 * inside an 8x8 cell with ~30% padding on each side; when each
 * glyph is rendered at the full `db_font_w` and the next glyph
 * starts `db_font_w` to the right, the visible inter-character
 * gap reads as huge.  `db_advance_w` is the X step used by the
 * text path; it stays slightly narrower than `db_font_w` so
 * adjacent glyphs share their padding columns.  The TEXTURE
 * width still uses `db_font_w` so letters aren't squished —
 * only the X step shrinks.  Truncation / max-char math derives
 * from `db_advance_w` so text uses the actual on-screen density. */
static int db_advance_w = DB_BASE_FONT_W;
static int db_row_h    = DB_BASE_FONT_H + DB_BASE_ROW_PAD;
static int db_header_h = DB_BASE_FONT_H + DB_BASE_HEADER_PAD;
static int db_search_h = DB_BASE_FONT_H + DB_BASE_SEARCH_PAD;
static int db_pad      = DB_BASE_PAD;
static int db_grip     = DB_BASE_GRIP_SIZE;
static int db_min_w    = DB_BASE_MIN_W;
static int db_min_h    = DB_BASE_MIN_H;

/* ------------------------------------------------------------------ */
/* Cvars                                                               */
/* ------------------------------------------------------------------ */

static cvar_t *db_index_autoscan;
static cvar_t *cl_demo_browser_alpha;
static cvar_t *cl_demo_browser_scale;
static cvar_t *cl_demo_browser_x;
static cvar_t *cl_demo_browser_y;
static cvar_t *cl_demo_browser_w;
static cvar_t *cl_demo_browser_h;
static cvar_t *cl_demo_browser_show_details;
static cvar_t *cl_demo_browser_row_colors;
static cvar_t *cl_demo_browser_pillarbox_workspace;
static cvar_t *cl_demo_browser_show_broken;
/* Opt-in visibility for demos found inside engine-visible pack /
 * container paths. Hidden by default so the list feels like the
 * user's demo library. */
cvar_t        *cl_demo_browser_show_packed;
static cvar_t *cl_demo_browser_fullscreen;
/* Persist last opened tab across sessions.  When `_remember_tab` is
 * non-zero (default) the browser reopens on whatever view (All /
 * Favorites / Date / Mod / POV) was active last time it closed.
 * `_last_tab` is the integer enum value (db_view_kind_t) of that
 * tab, written every time the user switches via the chips. */
static cvar_t *cl_demo_browser_remember_tab;
static cvar_t *cl_demo_browser_last_tab;

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static bool     db_visible;
/* Search bar becomes a real focusable field — phase-1 follow-up UI
 * parity pass. Click inside the search rect focuses it; clicking
 * elsewhere unfocuses. Characters enter the search buffer only while
 * focused, so the overlay no longer eats every keystroke globally.
 * Esc unfocuses first, then closes on the next press. Pattern mirrored
 * from serverbrowser.c so the two overlays behave identically. */
static bool     db_search_focused;

/* Window rectangle, recomputed each draw. */
static int      db_win_x, db_win_y, db_win_w, db_win_h;

/* Layout slots. */
static int      db_header_y;
static int      db_close_x, db_close_y, db_close_w, db_close_h;
static int      db_cfg_x, db_cfg_y, db_cfg_w, db_cfg_h;    /* gear */
static int      db_fs_x, db_fs_y, db_fs_w, db_fs_h;        /* [F] */
/* "Play selected (N)" pill in the browser chrome. Only enabled
 * when PL_SelectedCount() > 0. Rendered left of the fullscreen
 * toggle in the right-to-left chrome cluster. */
static int      db_playsel_x, db_playsel_y, db_playsel_w, db_playsel_h;
/* Q2PRO-X 2026-04-26 follow-up: "Clear selection" button in the chrome.
 * Only sized / drawn when PL_SelectedCount() > 0 — width is set to 0
 * when the playlist is empty so mouse hits in that area pass through. */
static int      db_selclear_x, db_selclear_y, db_selclear_w, db_selclear_h;
/* Per-row selection checkbox rect, populated each frame inside
 * the row-draw loop as the current row's tick-hitbox. Single
 * static slot is fine — the row-click dispatcher re-derives its
 * own per-row hitbox from `db_checkbox_w` + `ry`. */
static int      db_checkbox_w;
static int      db_search_y, db_search_x, db_search_w;
static int      db_search_clr_x, db_search_clr_w;
static int      db_list_x, db_list_y, db_list_w, db_list_h;
static int      db_list_hdr_y, db_list_hdr_h;
static int      db_detail_x, db_detail_y, db_detail_w, db_detail_h;
/* Favorite-action button at the top of the detail pane.  Mirrors
 * the server browser's "Add to Fav / Del from Fav" button pattern.
 * Visible only when the selected row is a demo leaf; w==0 when
 * hidden so click hit-tests pass through. */
static int      db_fav_btn_x, db_fav_btn_y, db_fav_btn_w, db_fav_btn_h;
static int      db_status_y;
static int      db_index_y, db_index_h, db_index_auto_x, db_index_refresh_x;
static int      db_index_auto_w, db_index_refresh_w;
static int      db_grip_x, db_grip_y;

/* Tab bar variables declared after the view-model enum below. */

/* HUD-space mouse. */
static int      db_mouse_px, db_mouse_py;
static int      db_hud_scale_w, db_hud_scale_h;
static int      db_hud_w, db_hud_h;

/* Drag / resize. */
static bool     db_dragging;
static int      db_drag_start_mx, db_drag_start_my;
static int      db_drag_start_wx, db_drag_start_wy;
static bool     db_resizing;
static int      db_resize_start_mx, db_resize_start_my;
static int      db_resize_start_w,  db_resize_start_h;

/* Search buffer. */
static char     db_search_buf[DB_MAX_SEARCH];
static int      db_search_len;
/* Cursor position for mid-string editing. Ranges over
 * [0 .. db_search_len] so LEFT/RIGHT/HOME/END, backspace + del at
 * arbitrary cursor position, and paste at cursor all work like a
 * normal single-line text field. */
static int      db_search_cursor;
static bool     db_search_dirty = true;

/* Parsed query. */
typedef struct {
    char terms[DB_MAX_FREE_TERMS][DB_MAX_FREE_LEN];
    int  n_terms;
} db_free_t;

typedef enum {
    DB_KEY_NONE = 0,
    DB_KEY_MAP,
    DB_KEY_PLAYER,
    DB_KEY_TYPE,
    DB_KEY_MOD,
    DB_KEY_POV,
    DB_KEY_BROKEN,
} db_keyfield_t;

typedef struct {
    db_keyfield_t field;
    char          values[DB_MAX_KEY_VALS][DB_MAX_KEY_VAL_LEN];
    int           n_values;
} db_keyterm_t;

typedef struct {
    db_free_t    free;
    db_keyterm_t keys[DB_MAX_KEY_TERMS];
    int          n_keys;
    bool         bad;   /* set on syntactically obvious garbage */
} db_query_t;

static db_query_t db_query;

/* Filter result: indices into the central index.  Holds ALL demos
 * passing the search/chip/broken/packed gates, sorted by the active
 * column.  Tree views (Date/Mod/POV) walk this list to build their
 * group/demo row layouts; the flat All view shows it 1:1. */
static int     *db_filter;
static int      db_filter_cap;
static int      db_filter_count;

/* ------------------------------------------------------------------ */
/* Browser view-model layer (Patch 2 of the multi-view upgrade)        */
/* ------------------------------------------------------------------ */

/* Active view kind. Tabs select between flat and tree organizations
 * over the same filtered demo list. The exact kinds are:
 *   ALL        — flat list, identical to pre-multi-view behaviour
 *   FAVORITES  — flat list, only demos whose path is in DBS
 *   DATE       — tree: year / month / demos
 *   MOD        — tree: mod / year / month / demos
 *   POV        — tree: pov / year / month / demos
 *
 * MAP is a possible future view; the enum slot is reserved so adding
 * it later doesn't shift anything that currently exists. */
typedef enum {
    DB_VIEW_ALL = 0,
    DB_VIEW_FAVORITES,
    DB_VIEW_DATE,
    DB_VIEW_MOD,
    /* Q2PRO-X 2026-04-28 v2: real "By Map" tree.  Inserted between
     * MOD and POV; legacy persisted integer values for POV (4) shift
     * to 5, but `cl_demo_browser_last_tab` is parsed string-first
     * (see db_view_from_name_or_legacy_int) so pre-v2 configs that
     * stored "pov" land on the new POV slot correctly.  Only legacy
     * integer-form configs migrate via the digit fallback below. */
    DB_VIEW_MAP,
    DB_VIEW_POV,
    DB_VIEW_CURRENT, /* append: preserve legacy saved numeric tabs */
    DB_VIEW_COUNT
} db_view_kind_t;

/* Q2PRO-X 2026-04-26: stable string names for the persisted last-tab
 * cvar.  Decoupling the on-disk form from `db_view_kind_t` integer
 * values means a future enum reorder / insert won't make existing
 * configs land on the wrong tab on next launch. */
static const char *db_view_name(db_view_kind_t k)
{
    switch (k) {
    case DB_VIEW_ALL:       return "all";
    case DB_VIEW_FAVORITES: return "favorites";
    case DB_VIEW_DATE:      return "date";
    case DB_VIEW_MOD:       return "mod";
    case DB_VIEW_MAP:       return "map";
    case DB_VIEW_POV:       return "pov";
    case DB_VIEW_CURRENT:   return "current";
    default:                return "all";
    }
}

/* Parse a tab identifier with legacy compatibility:
 *   - empty / NULL                    → DB_VIEW_ALL, returns true.
 *   - exact match against a name      → that view, returns true.
 *   - integer 0..DB_VIEW_COUNT-1      → legacy enum value, returns true
 *                                       (covers configs written before
 *                                       the string-form switch).
 *   - anything else                   → returns false, *out untouched. */
static bool db_view_from_name_or_legacy_int(const char *s, db_view_kind_t *out)
{
    if (!s || !*s) {
        if (out) *out = DB_VIEW_ALL;
        return true;
    }
    for (int k = 0; k < DB_VIEW_COUNT; k++) {
        if (!Q_stricmp(s, db_view_name((db_view_kind_t)k))) {
            if (out) *out = (db_view_kind_t)k;
            return true;
        }
    }
    /* Legacy integer form: digits only. */
    bool digits = true;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') { digits = false; break; }
    }
    if (digits) {
        int v = atoi(s);
        if (v >= 0 && v < DB_VIEW_COUNT) {
            if (out) *out = (db_view_kind_t)v;
            return true;
        }
    }
    return false;
}

typedef enum {
    DB_ROW_GROUP = 0,
    DB_ROW_DEMO  = 1,
} db_view_row_type_t;

/* One visible row in the active view. Selection / scrolling /
 * scrollbar / playlist queue building all operate over this array.
 * `entry_index` is a DI index for demo rows, -1 for groups. */
typedef struct {
    uint8_t  type;          /* db_view_row_type_t */
    uint8_t  level;         /* indent level: 0 top group / demos in flat views */
    int      entry_index;   /* DI index for DB_ROW_DEMO; -1 otherwise */
    int      child_count;   /* filtered demos under this group (groups only) */
    bool     expanded;      /* groups only — UI expansion state */
    char     label[128];
    char     key[256];      /* stable expansion key, e.g. "date/2026/04" */
} db_view_row_t;

static db_view_row_t *db_view_rows;
static int            db_view_row_cap;
static int            db_view_row_count;

static db_view_kind_t db_view_kind = DB_VIEW_ALL;

/* Tab bar (Patch 3 of multi-view upgrade) — sits between the search
 * input and the chip row.  Per-tab x/w cached so click hit tests can
 * map mouse coordinates back to the tab kind without re-running the
 * label-width math. */
static int      db_tab_y, db_tab_h, db_tab_item_h;
static int      db_tab_row_y[DB_VIEW_COUNT];
static bool     db_tabs_compact;
static ui_hover_hint_t db_hover_hint;
static char     db_seen_game[MAX_QPATH];
static unsigned db_projection_revision;
static int      db_tab_x[DB_VIEW_COUNT];
static int      db_tab_w[DB_VIEW_COUNT];

/* Forward decls — db_set_view sits in the view-model section before
 * the path-keyed selection helpers, so we declare them here. */
static void db_capture_selected_path(char *out, size_t outsz);
static void db_restore_selected_path(const char *path);

/* ------------------------------------------------------------------ */
/* Tree-view expansion state (Patch 4)                                 */
/* ------------------------------------------------------------------ */

/* Set of expanded group keys.  Keys are stable strings like
 * `date/2026`, `mod/opentdm/2026/04`, `map/q2dm1`, `pov/whois`.
 * Default is collapsed; expansion survives view rebuilds during
 * the same browser session but is NOT persisted to disk. */
#define DB_MAX_EXPANDED_KEYS  256
#define DB_EXPANDED_KEY_LEN   256

static char db_expanded_keys[DB_MAX_EXPANDED_KEYS][DB_EXPANDED_KEY_LEN];
static int  db_expanded_count;

static bool db_key_is_expanded(const char *key)
{
    if (!key || !*key) return false;
    for (int i = 0; i < db_expanded_count; i++) {
        if (!strcmp(db_expanded_keys[i], key)) return true;
    }
    return false;
}

static void db_key_set_expanded(const char *key, bool expanded)
{
    if (!key || !*key) return;
    int idx = -1;
    for (int i = 0; i < db_expanded_count; i++) {
        if (!strcmp(db_expanded_keys[i], key)) { idx = i; break; }
    }
    if (expanded) {
        if (idx >= 0) return;
        if (db_expanded_count >= DB_MAX_EXPANDED_KEYS) return;
        Q_strlcpy(db_expanded_keys[db_expanded_count++], key,
                  DB_EXPANDED_KEY_LEN);
    } else {
        if (idx < 0) return;
        for (int i = idx; i < db_expanded_count - 1; i++)
            memcpy(db_expanded_keys[i], db_expanded_keys[i + 1],
                   DB_EXPANDED_KEY_LEN);
        db_expanded_count--;
    }
}

static void db_key_toggle_expanded(const char *key)
{
    db_key_set_expanded(key, !db_key_is_expanded(key));
}

/* Pull year/month (1-12) from an mtime. Returns false on bogus input
 * so callers can route the entry to an "(unknown date)" bucket. */
static bool db_mtime_year_month(int64_t mtime, int *out_year, int *out_month)
{
    if (mtime <= 0) return false;
    time_t t = (time_t)mtime;
    struct tm tmv;
#ifdef _WIN32
    /* localtime_s on MSVCRT, localtime_r on POSIX — MinGW has both,
     * use the unsuffixed call which the project already uses
     * elsewhere (e.g. demo_index.c logging). */
    struct tm *lt = localtime(&t);
    if (!lt) return false;
    tmv = *lt;
#else
    if (!localtime_r(&t, &tmv)) return false;
#endif
    *out_year  = tmv.tm_year + 1900;
    *out_month = tmv.tm_mon + 1;
    return true;
}

static const char *db_month_name(int month)
{
    static const char *names[13] = {
        "?",
        "January", "February", "March",     "April",
        "May",     "June",     "July",      "August",
        "September","October", "November",  "December",
    };
    if (month < 1 || month > 12) return "?";
    return names[month];
}

/* Forward decl — defined just below the rebuild_view branches. */
static void db_view_reserve(int need);

/* Append a single view row, growing storage as needed. Returns the
 * fresh row pointer (do not retain across subsequent appends — the
 * underlying array can reallocate). */
static db_view_row_t *db_view_append(void)
{
    db_view_reserve(db_view_row_count + 1);
    db_view_row_t *r = &db_view_rows[db_view_row_count++];
    memset(r, 0, sizeof(*r));
    return r;
}

/* Tree node used internally by builders to aggregate filtered demos
 * before flushing them to view rows. The builder walks db_filter[]
 * once, bucketing into a top-level array indexed by primary key
 * (year for DATE, mod for MOD, pov for POV); each top-level node
 * has a small array of secondary nodes (year for MOD/POV, month
 * for everything). */
#define DB_MAX_TREE_NODES   256

typedef struct {
    char     label[64];
    char     key[256];   /* full expansion key */
    int     *demo_idxs;  /* heap, owned; di indices for leaves under this node */
    int      demo_count;
    int      demo_cap;
    int      sort_year;  /* used to sort year/month groups desc */
    int      sort_month;
} db_tree_leaf_t;

typedef struct {
    char            label[64];
    char            key[256];
    int             sort_year;
    db_tree_leaf_t *months;     /* heap, sorted month nodes */
    int             month_count;
} db_tree_year_t;

typedef struct {
    char            label[64];     /* mod / pov label, or empty for DATE */
    char            key[256];
    db_tree_year_t *years;
    int             year_count;
} db_tree_top_t;

static db_tree_top_t *db_tree_tops;
static int            db_tree_top_count;

static void db_tree_clear(void)
{
    for (int i = 0; i < db_tree_top_count; i++) {
        db_tree_top_t *t = &db_tree_tops[i];
        for (int j = 0; j < t->year_count; j++) {
            db_tree_year_t *y = &t->years[j];
            for (int k = 0; k < y->month_count; k++)
                Z_Free(y->months[k].demo_idxs);
            Z_Free(y->months);
        }
        Z_Free(t->years);
    }
    Z_Free(db_tree_tops);
    db_tree_tops      = NULL;
    db_tree_top_count = 0;
}

/* Find or alloc a top-level node by `top_key` (DATE: empty fixed
 * key, MOD: mod string, POV: pov string).  Returns the index. */
static int db_tree_find_or_alloc_top(const char *label, const char *key)
{
    for (int i = 0; i < db_tree_top_count; i++)
        if (!strcmp(db_tree_tops[i].key, key)) return i;
    db_tree_tops = Z_Realloc(db_tree_tops,
                             sizeof(db_tree_top_t) * (db_tree_top_count + 1));
    db_tree_top_t *t = &db_tree_tops[db_tree_top_count];
    memset(t, 0, sizeof(*t));
    Q_strlcpy(t->label, label, sizeof(t->label));
    Q_strlcpy(t->key,   key,   sizeof(t->key));
    return db_tree_top_count++;
}

static int db_tree_find_or_alloc_year(db_tree_top_t *t, int year,
                                       const char *key_prefix)
{
    for (int i = 0; i < t->year_count; i++)
        if (t->years[i].sort_year == year) return i;
    t->years = Z_Realloc(t->years,
                         sizeof(db_tree_year_t) * (t->year_count + 1));
    db_tree_year_t *y = &t->years[t->year_count];
    memset(y, 0, sizeof(*y));
    y->sort_year = year;
    Q_snprintf(y->label, sizeof(y->label), "%d", year);
    Q_snprintf(y->key,   sizeof(y->key),   "%s/%d", key_prefix, year);
    return t->year_count++;
}

static int db_tree_find_or_alloc_month(db_tree_year_t *y, int month,
                                        const char *key_prefix)
{
    for (int i = 0; i < y->month_count; i++)
        if (y->months[i].sort_month == month) return i;
    y->months = Z_Realloc(y->months,
                          sizeof(db_tree_leaf_t) * (y->month_count + 1));
    db_tree_leaf_t *m = &y->months[y->month_count];
    memset(m, 0, sizeof(*m));
    m->sort_month = month;
    m->sort_year  = y->sort_year;
    Q_strlcpy(m->label, db_month_name(month), sizeof(m->label));
    Q_snprintf(m->key, sizeof(m->key), "%s/%02d", key_prefix, month);
    return y->month_count++;
}

static void db_leaf_append_demo(db_tree_leaf_t *m, int di_idx)
{
    if (m->demo_count >= m->demo_cap) {
        int cap = m->demo_cap ? m->demo_cap * 2 : 8;
        m->demo_idxs = Z_Realloc(m->demo_idxs, sizeof(int) * cap);
        m->demo_cap  = cap;
    }
    m->demo_idxs[m->demo_count++] = di_idx;
}

/* Sort comparators for the tree backbone. Years desc, months desc,
 * top-level mods/povs alphabetical (with `baseq2` first for mods).
 * Demos inside a month already arrive in db_filter[] order which
 * reflects the user's column sort, so they're appended as-is. */
static int db_cmp_year_desc(const void *a, const void *b)
{
    const db_tree_year_t *ya = a, *yb = b;
    return yb->sort_year - ya->sort_year;
}

static int db_cmp_month_desc(const void *a, const void *b)
{
    const db_tree_leaf_t *ma = a, *mb = b;
    return mb->sort_month - ma->sort_month;
}

static int db_cmp_top_alpha(const void *a, const void *b)
{
    const db_tree_top_t *ta = a, *tb = b;
    /* `baseq2` first for mod trees (label exactly equals "baseq2");
     * otherwise pure alphabetical, case-insensitive. */
    bool a_base = !Q_stricmp(ta->label, "baseq2");
    bool b_base = !Q_stricmp(tb->label, "baseq2");
    if (a_base && !b_base) return -1;
    if (!a_base && b_base) return  1;
    return Q_stricmp(ta->label, tb->label);
}

/* Emit the gathered tree as view rows, honoring expansion state. */
static void db_tree_emit_rows(void)
{
    /* Sort layers. */
    if (db_tree_top_count > 1)
        qsort(db_tree_tops, db_tree_top_count,
              sizeof(db_tree_top_t), db_cmp_top_alpha);
    for (int i = 0; i < db_tree_top_count; i++) {
        db_tree_top_t *t = &db_tree_tops[i];
        if (t->year_count > 1)
            qsort(t->years, t->year_count,
                  sizeof(db_tree_year_t), db_cmp_year_desc);
        for (int j = 0; j < t->year_count; j++) {
            db_tree_year_t *y = &t->years[j];
            if (y->month_count > 1)
                qsort(y->months, y->month_count,
                      sizeof(db_tree_leaf_t), db_cmp_month_desc);
        }
    }

    /* Determine if the tree has a real top level (mod/pov) or only
     * year/month (date).  The latter case has a single empty-key
     * top-level wrapper that we should not display as a row.  */
    bool has_top_level = (db_tree_top_count > 0 &&
                          db_tree_tops[0].key[0] != 0 &&
                          /* DATE: synthetic top, key="date" but treated
                           * as pass-through; first level shown is year. */
                          strncmp(db_tree_tops[0].key, "date", 4) != 0);

    for (int i = 0; i < db_tree_top_count; i++) {
        db_tree_top_t *t = &db_tree_tops[i];
        /* total demo count under this top */
        int total_demos = 0;
        for (int j = 0; j < t->year_count; j++)
            for (int k = 0; k < t->years[j].month_count; k++)
                total_demos += t->years[j].months[k].demo_count;
        if (total_demos == 0) continue;

        bool top_expanded = false;
        if (has_top_level) {
            db_view_row_t *r = db_view_append();
            r->type        = DB_ROW_GROUP;
            r->level       = 0;
            r->entry_index = -1;
            r->child_count = total_demos;
            r->expanded    = db_key_is_expanded(t->key);
            Q_snprintf(r->label, sizeof(r->label), "%s (%d)",
                       t->label, total_demos);
            Q_strlcpy(r->key, t->key, sizeof(r->key));
            top_expanded = r->expanded;
        } else {
            top_expanded = true;  /* no top-level row, walk straight in */
        }
        if (!top_expanded) continue;

        for (int j = 0; j < t->year_count; j++) {
            db_tree_year_t *y = &t->years[j];
            int year_demos = 0;
            for (int k = 0; k < y->month_count; k++)
                year_demos += y->months[k].demo_count;
            if (year_demos == 0) continue;

            db_view_row_t *yr = db_view_append();
            yr->type        = DB_ROW_GROUP;
            yr->level       = has_top_level ? 1 : 0;
            yr->entry_index = -1;
            yr->child_count = year_demos;
            yr->expanded    = db_key_is_expanded(y->key);
            Q_snprintf(yr->label, sizeof(yr->label), "%s (%d)",
                       y->label, year_demos);
            Q_strlcpy(yr->key, y->key, sizeof(yr->key));

            if (!yr->expanded) continue;

            for (int k = 0; k < y->month_count; k++) {
                db_tree_leaf_t *m = &y->months[k];
                if (m->demo_count == 0) continue;

                db_view_row_t *mr = db_view_append();
                mr->type        = DB_ROW_GROUP;
                mr->level       = has_top_level ? 2 : 1;
                mr->entry_index = -1;
                mr->child_count = m->demo_count;
                mr->expanded    = db_key_is_expanded(m->key);
                Q_snprintf(mr->label, sizeof(mr->label), "%s (%d)",
                           m->label, m->demo_count);
                Q_strlcpy(mr->key, m->key, sizeof(mr->key));

                if (!mr->expanded) continue;

                for (int n = 0; n < m->demo_count; n++) {
                    db_view_row_t *dr = db_view_append();
                    dr->type        = DB_ROW_DEMO;
                    dr->level       = has_top_level ? 3 : 2;
                    dr->entry_index = m->demo_idxs[n];
                    dr->child_count = 0;
                }
            }
        }
    }
}

/* Q2PRO-X 2026-04-28 v2: append one demo to the tree under
 * (top_label, top_key) for a given filter index.  Date is shared
 * across all virtual appearances since it's a property of the file
 * itself, not of the segment. */
static void db_tree_append_demo_under(int filter_idx,
                                      const char *top_label,
                                      const char *top_key,
                                      int year, int month)
{
    int ti = db_tree_find_or_alloc_top(top_label, top_key);
    db_tree_top_t *t = &db_tree_tops[ti];
    int yr_year = (year > 0) ? year : 1970;
    int yi = db_tree_find_or_alloc_year(t, yr_year, t->key);
    db_tree_year_t *y = &t->years[yi];
    int mn_month = (month > 0) ? month : 1;
    int mi = db_tree_find_or_alloc_month(y, mn_month, y->key);
    db_tree_leaf_t *m = &y->months[mi];
    db_leaf_append_demo(m, db_filter[filter_idx]);
}

/* Q2PRO-X 2026-04-28 v2: append one demo under EVERY token in `csv`
 * (or the single `fallback` if the CSV is empty), with key prefix
 * `prefix` so different views never collide.  This is the "virtual
 * row" engine — one physical demo can appear under multiple
 * virtual top groups without duplicating its filter/playlist
 * identity (which stays keyed on `e->path`). */
static void db_tree_append_csv_or_single(int filter_idx,
                                         const char *csv,
                                         const char *fallback,
                                         const char *prefix,
                                         int year, int month)
{
    char top_key[256];
    if (csv && csv[0]) {
        const char *p = csv;
        while (*p) {
            const char *e = strchr(p, ',');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            char tok[128];
            if (len >= sizeof(tok)) len = sizeof(tok) - 1;
            memcpy(tok, p, len);
            tok[len] = '\0';
            if (tok[0]) {
                Q_snprintf(top_key, sizeof(top_key), "%s/%s", prefix, tok);
                db_tree_append_demo_under(filter_idx, tok, top_key,
                                          year, month);
            }
            if (!e) break;
            p = e + 1;
        }
    } else if (fallback && fallback[0]) {
        Q_snprintf(top_key, sizeof(top_key), "%s/%s", prefix, fallback);
        db_tree_append_demo_under(filter_idx, fallback, top_key,
                                  year, month);
    }
}

/* Tree builder dispatch. Walks db_filter[] and groups entries by the
 * specified primary key (year for DATE, mod for MOD, map for MAP,
 * pov for POV).  For MOD / MAP / POV a single physical demo can
 * appear under multiple virtual top groups when its aggregate CSV
 * field carries more than one token (multi-segment demo, MVD2 with
 * many chaseable players, etc.). */
static void db_build_tree(db_view_kind_t kind)
{
    db_tree_clear();

    for (int i = 0; i < db_filter_count; i++) {
        const di_entry_t *e = DI_GetEntry(db_filter[i]);
        if (!e) continue;

        int year, month;
        if (!db_mtime_year_month(e->mtime, &year, &month)) {
            year = 0; month = 0;
        }

        switch (kind) {
        case DB_VIEW_DATE:
            db_tree_append_demo_under(i, "date", "date", year, month);
            break;
        case DB_VIEW_MOD: {
            const char *fallback = (e->mod && e->mod[0]) ? e->mod : "baseq2";
            db_tree_append_csv_or_single(i, e->mods, fallback, "mod",
                                         year, month);
            break;
        }
        case DB_VIEW_MAP: {
            const char *fallback = (e->map && e->map[0]) ? e->map : "(unknown)";
            db_tree_append_csv_or_single(i, e->maps, fallback, "map",
                                         year, month);
            break;
        }
        case DB_VIEW_POV: {
            const char *fallback = (e->pov && e->pov[0]) ? e->pov : "(none)";
            db_tree_append_csv_or_single(i, e->pov_keys, fallback, "pov",
                                         year, month);
            break;
        }
        default:
            continue;
        }
    }

    db_tree_emit_rows();
    db_tree_clear();
}

/* Convenience accessors. `entry` returns the di_entry_t* iff the row
 * at `idx` is a demo leaf; group rows and out-of-range indices return
 * NULL. Replaces the direct `DI_GetEntry(db_filter[..])` pattern that
 * the flat-list browser used. */
static const di_entry_t *db_view_demo(int idx)
{
    if (idx < 0 || idx >= db_view_row_count) return NULL;
    const db_view_row_t *r = &db_view_rows[idx];
    if (r->type != DB_ROW_DEMO) return NULL;
    return DI_GetEntry(r->entry_index);
}

static int db_view_demo_count(void)
{
    int n = 0;
    for (int i = 0; i < db_view_row_count; i++)
        if (db_view_rows[i].type == DB_ROW_DEMO) n++;
    return n;
}

static void db_view_reserve(int need)
{
    if (need <= db_view_row_cap) return;
    int cap = db_view_row_cap ? db_view_row_cap : 64;
    while (cap < need) cap *= 2;
    db_view_rows = Z_Realloc(db_view_rows, sizeof(db_view_row_t) * cap);
    db_view_row_cap = cap;
}

/* Build view rows for the active view from db_filter[].
 *
 * DB_VIEW_ALL       — flat 1:1 mapping over db_filter[].
 * DB_VIEW_FAVORITES — flat list of favorited demos that exist in the index.
 * DB_VIEW_DATE / MOD / MAP / POV — tree builders.  MAP and POV
 *                  emit virtual rows per aggregate-CSV token so
 *                  multi-segment / multi-POV demos appear under
 *                  every applicable top group without duplicating
 *                  favorites / playlist / selection state. */
static void db_rebuild_view(void)
{
    db_view_row_count = 0;
    db_view_reserve(db_filter_count);

    if (db_view_kind == DB_VIEW_FAVORITES) {
        DBS_EnsureLoaded();
        for (int i = 0; i < db_filter_count; i++) {
            const di_entry_t *e = DI_GetEntry(db_filter[i]);
            if (!e || !e->path || !DBS_IsFavorite(e->path)) continue;
            db_view_row_t *r = &db_view_rows[db_view_row_count++];
            memset(r, 0, sizeof(*r));
            r->type        = DB_ROW_DEMO;
            r->level       = 0;
            r->entry_index = db_filter[i];
        }
        return;
    }

    if (db_view_kind == DB_VIEW_DATE ||
        db_view_kind == DB_VIEW_MOD  ||
        db_view_kind == DB_VIEW_MAP  ||
        db_view_kind == DB_VIEW_POV) {
        db_build_tree(db_view_kind);
        return;
    }

    /* Flat rows: all sources, or strictly the active storage mod. */
    for (int i = 0; i < db_filter_count; i++) {
        const di_entry_t *e = DI_GetEntry(db_filter[i]);
        const char *active = FS_ActiveGame();
        if (!*active) active = BASEGAME;
        if (db_view_kind == DB_VIEW_CURRENT &&
            (!e || !e->source_mod || Q_stricmp(e->source_mod, active))) continue;
        db_view_row_t *r = &db_view_rows[db_view_row_count++];
        memset(r, 0, sizeof(*r));
        r->type        = DB_ROW_DEMO;
        r->level       = 0;
        r->entry_index = db_filter[i];
        r->child_count = 0;
    }
}

/* Switch the active tab — captures selection by raw demo path,
 * rebuilds view rows for the new kind, and tries to restore the
 * same demo if it's visible in the new layout. */
static void db_set_view(db_view_kind_t kind)
{
    if ((int)kind < 0 || (int)kind >= DB_VIEW_COUNT) return;
    if (kind == db_view_kind) return;
    char saved[MAX_OSPATH];
    db_capture_selected_path(saved, sizeof(saved));
    db_view_kind = kind;
    /* Persist the new tab so the next session restores it (when
     * cl_demo_browser_remember_tab is on, default).  Cvar's archive
     * flag handles disk persistence on the usual cfg-write path.
     * Stored as the stable string name (decoupled from db_view_kind_t
     * integer values) so future enum reorders don't misroute. */
    if (cl_demo_browser_last_tab)
        Cvar_Set("cl_demo_browser_last_tab", db_view_name(kind));
    db_rebuild_view();
    db_restore_selected_path(saved);
    /* Detail scroll is reset by db_restore_selected_path's caller
     * pattern (db_rebuild_filter); we don't touch it here so that a
     * tab switch which lands on the same demo doesn't lose the
     * user's reading position in the detail pane. */
}

/* Forward-declared tiny utilities — used by helpers below that sit
 * before the main utility block. */
static int db_max(int a, int b) { return a > b ? a : b; }
static int db_min(int a, int b) { return a < b ? a : b; }

/* Selection / scroll. */
static int      db_selected     = -1;   /* index into db_filter */
static int      db_scroll;
static int      db_visible_rows = 10;

/* Visible row-list scrollbar. Laid out to the right of the Date
 * column so it's obvious where to grab, and wide enough to click
 * reliably without obscuring row content. The thumb proportions
 * reflect `db_visible_rows / db_filter_count`; dragging the thumb
 * maps pixel delta back to row offset. Mouse-wheel scrolling
 * already works (K_MWHEEL* handlers) — the scrollbar is the
 * visible affordance + the drag path. */
static int      db_scrollbar_x, db_scrollbar_y, db_scrollbar_w, db_scrollbar_h;
static int      db_scrollbar_thumb_y, db_scrollbar_thumb_h;
static bool     db_scrollbar_dragging;
static int      db_scrollbar_drag_offset;  /* mouse-y offset inside thumb at drag start */

/* Detail pane scroll. */
static int      db_detail_scroll;

/* Transient status-bar message. Set by pre-flight checks (e.g.
 * missing map) to tell the user *why* a demo didn't start without
 * the misleading "Invalid quake path" the lower layers would
 * print. Displayed in the status bar with an accent colour and
 * expires after a few seconds so the normal row-count status
 * returns. */
#define DB_STATUS_MSG_MS   6000
static char     db_status_msg[256];
static unsigned db_status_msg_until_ms;

static void db_set_status_msg(const char *msg)
{
    Q_strlcpy(db_status_msg, msg ? msg : "", sizeof(db_status_msg));
    db_status_msg_until_ms = cls.realtime + DB_STATUS_MSG_MS;
}

/* Detail-pane text selection (right-side info panel). Mirrors the
 * cvar_browser.c pattern: on each real draw pass db_draw_wrapped
 * records one fragment per rendered line into db_frags[], which
 * click hit-testing, highlight drawing and Ctrl+C all consume.
 * Fragment capture is gated so only the detail pane's draws are
 * recorded; list rows are NOT selectable. */
#define DB_MAX_FRAGS      256
#define DB_FRAG_TEXT_MAX  256

typedef struct {
    int  x, y;                      /* HUD-space origin */
    int  glyph_count;               /* rendered glyph / cell count (NOT bytes) */
    char text[DB_FRAG_TEXT_MAX];    /* raw UTF-8 bytes for the rendered fragment.
                                     * Cyrillic 1 glyph = 2 bytes, so
                                     * `glyph_count` and the UTF-8 byte length
                                     * of `text` are NOT equal — selection /
                                     * copy code must walk codepoints to
                                     * convert glyph offsets to byte offsets. */
} db_frag_t;

static db_frag_t db_frags[DB_MAX_FRAGS];
static int       db_frag_count;
static bool      db_frag_capture;

/* Selection positions: (fragment_index, glyph/cell_offset). `_has` =
 * a finalised non-empty selection; `_active` = Mouse1 drag in
 * progress. Ctrl+A sets the whole fragment range; Ctrl+C flushes
 * the current selection to the clipboard.
 *
 * Q2PRO-X 2026-04-26: glyph offsets are CELL counts, not bytes.
 * For UTF-8 fragments (Cyrillic) one cell = 2 bytes, so any code
 * that wants to address `db_frags[].text` from a glyph offset MUST
 * walk codepoints — see db_copy_selection_text for the canonical
 * pattern. */
static bool db_sel_active;
static bool db_sel_has;
static int  db_sel_anc_frag, db_sel_anc_glyph;
static int  db_sel_foc_frag, db_sel_foc_glyph;

/* ------------------------------------------------------------------ */
/* Sort state (Patch 2)                                                */
/* ------------------------------------------------------------------ */

typedef enum {
    DB_SORT_FILENAME = 0,
    DB_SORT_MAP,
    DB_SORT_POV,
    DB_SORT_MOD,
    DB_SORT_TYPE,
    DB_SORT_SIZE,
    DB_SORT_DATE,
    DB_SORT_COUNT,
} db_sort_col_t;

static db_sort_col_t db_sort_col = DB_SORT_DATE;
static int           db_sort_dir = -1;   /* 1 = asc, -1 = desc; default newest-first */

/* Column metadata — label + click rect + glyph-width hint (in base
 * font units; scaled by db_font_w at draw time). Filled by the
 * layout pass; consumed by the header click handler. */
typedef struct {
    const char   *label;
    db_sort_col_t sort_key;
    int           x, w;
    int           glyphs;
} db_column_t;

static db_column_t db_columns[DB_SORT_COUNT];

/* Per-column width override in pixels. 0 means "use the computed
 * default for this column". Set by the splitter-drag handler so the
 * user's column layout survives as long as the overlay is visible;
 * cleared by Shutdown. Not persisted to a cvar in this pass — the
 * user explicitly asked only for drag to work, not for the widths to
 * survive restart. */
static int  db_col_w_overrides[DB_SORT_COUNT];

/* Column-splitter drag state — `idx` is the left column whose right
 * edge is being pulled; the matching right column absorbs the
 * opposite delta so the total list width stays constant. */
static bool db_col_resizing;
static int  db_col_resize_idx;
static int  db_col_resize_start_mx;
static int  db_col_resize_start_w_left;
static int  db_col_resize_start_w_right;

/* List / detail pane splitter — stores a user-override for the list
 * pane width in pixels (0 = default 60%). */
static int  db_list_w_override;
static bool db_listpane_resizing;
static int  db_listpane_resize_start_mx;
static int  db_listpane_resize_start_w;

/* ------------------------------------------------------------------ */
/* Structured-search chips (Patch 3)                                   */
/* ------------------------------------------------------------------ */

/* Three "chip" filters above the raw text search. Each chip carries a
 * single selected value that ANDs with the free-text / keyed search
 * pipeline when non-empty. Chips are independent of the search buffer
 * — they have their own state so clearing a chip is a one-click op and
 * does not require editing the text query. */
#define DB_CHIP_MAX_VAL   64

typedef enum {
    DB_CHIP_MAP = 0,
    DB_CHIP_PLAYER,
    DB_CHIP_MOD,
    DB_CHIP_TYPE,          /* dm2 / mvd2 cycle switch */
    DB_CHIP_COUNT,
} db_chip_kind_t;

typedef struct {
    char  value[DB_CHIP_MAX_VAL];
    int   x, y, w, h;           /* chip rect for click detection */
    int   close_x, close_w;     /* [x] sub-rect for chip clear */
} db_chip_t;

static db_chip_t db_chips[DB_CHIP_COUNT];

/* Dropdown state — which chip (if any) is currently open, plus a list
 * of unique values sourced from the central index on demand. The list
 * is sorted alphabetically and capped; an empty list means "no values
 * in this field in the index". */
#define DB_SUGGEST_MAX       512
#define DB_SUGGEST_VAL_MAX   64

static int  db_dropdown_chip = -1;      /* -1 = closed */
static int  db_dropdown_x, db_dropdown_y, db_dropdown_w, db_dropdown_h;
static int  db_dropdown_scroll;
static int  db_dropdown_hover = -1;
static char db_suggest_vals[DB_SUGGEST_MAX][DB_SUGGEST_VAL_MAX];
static int  db_suggest_count;

/* Autocomplete filter — characters typed while a chip dropdown is
 * open get appended here; the list below the filter line shows only
 * entries that contain the filter as a case-insensitive substring.
 * Enter picks the first filtered match. Mirrors what a modern
 * "search-as-you-type" dropdown expects. */
static char db_dropdown_filter[64];
static int  db_dropdown_filter_len;
static int  db_dropdown_filtered[DB_SUGGEST_MAX];
static int  db_dropdown_filtered_count;

/* ------------------------------------------------------------------ */
/* Server-browser-style header helpers                                 */
/* ------------------------------------------------------------------ */

/* Square-framed gear icon — exact copy of sb_draw_gear_icon so the two
 * overlays render the settings button identically. */
static void db_draw_gear_icon(int x, int y, int w, int h, uint32_t color)
{
    int size = db_min(w, h) - 6;
    if (size < 7)
        size = db_min(w, h) - 2;
    if (size < 5)
        return;

    int gx = x + (w - size) / 2;
    int gy = y + (h - size) / 2;
    int tooth = db_max(1, size / 5);
    int core  = db_max(2, size / 3);
    int cx = gx + (size - core) / 2;
    int cy = gy + (size - core) / 2;

    R_DrawFill32(cx, gy, core, tooth, color);
    R_DrawFill32(cx, gy + size - tooth, core, tooth, color);
    R_DrawFill32(gx, cy, tooth, core, color);
    R_DrawFill32(gx + size - tooth, cy, tooth, core, color);
    R_DrawFill32(gx + tooth,                gy + tooth,                tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2,     gy + tooth,                tooth, tooth, color);
    R_DrawFill32(gx + tooth,                gy + size - tooth * 2,     tooth, tooth, color);
    R_DrawFill32(gx + size - tooth * 2,     gy + size - tooth * 2,     tooth, tooth, color);
    R_DrawFill32(cx, cy, core, core, color);
}

/* Open the Q2PRO-X / Demo Browser settings menu and arrange for the
 * overlay to reopen when the user backs out of it — matches the
 * server-browser gear flow so the two overlays feel identical. */
static void db_open_settings_menu(void)
{
    db_visible = false;
    db_dragging = db_resizing = false;
    db_dropdown_chip = -1;
    db_search_focused = false;
    UI_OpenMenu(UIMENU_NONE);
    UI_SetCloseReturnCommand("demo_browser_open\n");
    Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_demobrowser\n");
}

/* ------------------------------------------------------------------ */
/* Forward decls                                                       */
/* ------------------------------------------------------------------ */

static void db_rebuild_filter(void);
static void db_save_geometry(void);
static void db_parse_query(void);
static void db_play_selected(void);
static void db_play_selected_queue(void);

/* Forward declarations for the locale helpers used by layout pass
 * (defined in the §"Russian chrome label helpers" block lower down).
 * Required because cb_compute_layout / list draw / column header
 * setup all live above the helper block. */
static int  db_glyph_count(const char *s);
static const char *db_L_index(bool refresh, bool busy);
static const char *db_L_tab_full(int kind);
static const char *db_L_tab_short(int kind);
static const char *db_L_col_filename(void);
static const char *db_L_col_map(void);
static const char *db_L_col_pov(void);
static const char *db_L_col_mod(void);
static const char *db_L_col_type(void);
static const char *db_L_col_size(void);
static const char *db_L_col_date(void);
static const char *db_L_col_primary(void);
static const char *db_L_clear_selection(void);

/* ------------------------------------------------------------------ */
/* Small utilities                                                     */
/* ------------------------------------------------------------------ */

/* Case-insensitive substring match; returns true if `needle` appears
 * anywhere in `hay`. Empty needle matches anything. */
static bool db_has(const char *hay, const char *needle)
{
    if (!needle || !*needle) return true;
    if (!hay) return false;
    return Q_stristr(hay, needle) != NULL;
}

/* Case-insensitive exact token match inside a comma-joined list.
 * Used for the `player:` keyed term so `player:fox` doesn't match
 * `foxxx`. */
static bool db_list_has_token(const char *joined, const char *token)
{
    if (!joined || !*joined || !token || !*token) return false;
    const char *p = joined;
    size_t tl = strlen(token);
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t seglen = comma ? (size_t)(comma - p) : strlen(p);
        if (seglen == tl && !Q_strncasecmp(p, token, tl))
            return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

static void db_cvar_set_int(cvar_t *cv, int v)
{
    if (!cv) return;
    Cvar_Set(cv->name, va("%d", v));
}

/* ------------------------------------------------------------------ */
/* Query parser                                                        */
/* ------------------------------------------------------------------ */

static db_keyfield_t db_key_from_name(const char *s)
{
    if (!s) return DB_KEY_NONE;
    if (!Q_stricmp(s, "map"))    return DB_KEY_MAP;
    if (!Q_stricmp(s, "player")) return DB_KEY_PLAYER;
    if (!Q_stricmp(s, "type"))   return DB_KEY_TYPE;
    if (!Q_stricmp(s, "mod"))    return DB_KEY_MOD;
    if (!Q_stricmp(s, "pov"))    return DB_KEY_POV;
    if (!Q_stricmp(s, "broken")) return DB_KEY_BROKEN;
    return DB_KEY_NONE;
}

/* Splits a `key:val1,val2` string into a db_keyterm_t. Returns true on
 * success, false if the key is unrecognised (caller then treats the
 * entire token as free text for graceful degradation). */
static bool db_parse_keyterm(const char *tok, db_keyterm_t *out)
{
    const char *colon = strchr(tok, ':');
    if (!colon || colon == tok)
        return false;

    char keybuf[16];
    size_t keylen = (size_t)(colon - tok);
    if (keylen >= sizeof(keybuf))
        return false;
    memcpy(keybuf, tok, keylen);
    keybuf[keylen] = 0;

    db_keyfield_t k = db_key_from_name(keybuf);
    if (k == DB_KEY_NONE)
        return false;

    memset(out, 0, sizeof(*out));
    out->field = k;

    const char *vp = colon + 1;
    while (*vp && out->n_values < DB_MAX_KEY_VALS) {
        const char *comma = strchr(vp, ',');
        size_t vl = comma ? (size_t)(comma - vp) : strlen(vp);
        if (vl == 0) {
            if (!comma) break;
            vp = comma + 1;
            continue;
        }
        if (vl >= DB_MAX_KEY_VAL_LEN) vl = DB_MAX_KEY_VAL_LEN - 1;
        memcpy(out->values[out->n_values], vp, vl);
        out->values[out->n_values][vl] = 0;
        out->n_values++;
        if (!comma) break;
        vp = comma + 1;
    }

    return out->n_values > 0;
}

static void db_parse_query(void)
{
    memset(&db_query, 0, sizeof(db_query));

    /* Tokenise on whitespace; no quoting support in v1 — keeps the
     * parser tiny and predictable. If a value must contain spaces the
     * user can use keyed syntax which locks the value to one token. */
    const char *p = db_search_buf;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *tok_start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t tok_len = (size_t)(p - tok_start);
        if (!tok_len) continue;

        char tok[DB_MAX_FREE_LEN * 2];
        if (tok_len >= sizeof(tok)) tok_len = sizeof(tok) - 1;
        memcpy(tok, tok_start, tok_len);
        tok[tok_len] = 0;

        /* Try keyed term first. */
        if (strchr(tok, ':') != NULL) {
            db_keyterm_t kt;
            if (db_parse_keyterm(tok, &kt)) {
                if (db_query.n_keys < DB_MAX_KEY_TERMS) {
                    db_query.keys[db_query.n_keys++] = kt;
                }
                continue;
            }
            /* Fall through: treat as free text. */
        }

        if (db_query.free.n_terms < DB_MAX_FREE_TERMS) {
            size_t n = tok_len;
            if (n >= DB_MAX_FREE_LEN) n = DB_MAX_FREE_LEN - 1;
            memcpy(db_query.free.terms[db_query.free.n_terms], tok, n);
            db_query.free.terms[db_query.free.n_terms][n] = 0;
            db_query.free.n_terms++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Filter evaluation                                                   */
/* ------------------------------------------------------------------ */

static bool db_entry_matches_keyterm(const di_entry_t *e, const db_keyterm_t *kt)
{
    /* OR across the term's values; true if any value matches. */
    for (int i = 0; i < kt->n_values; i++) {
        const char *v = kt->values[i];
        switch (kt->field) {
        case DB_KEY_MAP:
            /* Q2PRO-X 2026-04-28 v2: aggregate `maps` first
             * (multi-segment demos can have additional map keys
             * beyond the primary `map`), then fall back to single
             * `map` for legacy entries. */
            if (db_list_has_token(e->maps, v)) return true;
            if (db_has(e->maps, v))            return true;
            if (db_has(e->map, v))             return true;
            break;
        case DB_KEY_POV:
            /* v2: aggregate `pov_keys` first (covers chase targets
             * for DM2 / chaseable players for MVD2), then primary
             * `pov` fallback. */
            if (db_list_has_token(e->pov_keys, v)) return true;
            if (db_has(e->pov_keys, v))            return true;
            if (db_has(e->pov, v))                 return true;
            break;
        case DB_KEY_MOD:
            /* v2: aggregate `mods` first. */
            if (db_list_has_token(e->mods, v)) return true;
            if (db_has(e->mods, v))            return true;
            if (e->mod && e->mod[0]) {
                if (db_has(e->mod, v)) return true;
            } else {
                /* Treat empty mod as "baseq2" for matching convenience. */
                if (!Q_stricmp(v, "baseq2")) return true;
            }
            break;
        case DB_KEY_PLAYER:
            if (db_list_has_token(e->players, v)) return true;
            /* Also tolerate substring for prefix queries. */
            if (db_has(e->players, v)) return true;
            break;
        case DB_KEY_TYPE: {
            const char *label = DI_TypeLabel(e->type);
            if (!Q_stricmp(label, v)) return true;
            break;
        }
        case DB_KEY_BROKEN: {
            bool want = (!Q_stricmp(v, "1") || !Q_stricmp(v, "yes") ||
                         !Q_stricmp(v, "true"));
            bool broken = !!(e->flags & DI_FLAG_BROKEN);
            if (want == broken) return true;
            break;
        }
        default:
            break;
        }
    }
    return false;
}

static bool db_entry_matches_free(const di_entry_t *e, const char *term)
{
    /* Search matches against both raw and sanitised display forms.
     * A user typing the exact filename bytes still matches; a user
     * typing the ASCII-only form of a Cyrillic directory also
     * matches (against `display_path`). Both can be useful. */
    if (db_has(e->filename, term))         return true;
    if (db_has(e->display_filename, term)) return true;
    if (db_has(e->path, term))             return true;
    if (db_has(e->display_path, term))     return true;
    if (db_has(e->map, term))              return true;
    if (db_has(e->pov, term))              return true;
    if (db_has(e->mod, term))              return true;
    if (db_has(e->players, term))          return true;
    /* Q2PRO-X 2026-04-28 v2 aggregate keys for free-text search. */
    if (db_has(e->maps, term))             return true;
    if (db_has(e->pov_keys, term))         return true;
    if (db_has(e->mods, term))             return true;
    return false;
}

/* Evaluate a single chip's filter: true if the entry is admitted by
 * the chip's current value (or if the chip is empty). */
static bool db_entry_matches_chip(const di_entry_t *e, int kind)
{
    const char *v = db_chips[kind].value;
    if (!v || !*v) return true;   /* no filter */
    switch (kind) {
    case DB_CHIP_MAP:
        /* Q2PRO-X 2026-04-28 v2: aggregate `maps` first. */
        if (db_list_has_token(e->maps, v)) return true;
        if (db_has(e->maps, v))            return true;
        return db_has(e->map, v);
    case DB_CHIP_PLAYER:
        if (db_list_has_token(e->players, v)) return true;
        return db_has(e->players, v);
    case DB_CHIP_MOD:
        /* v2: aggregate `mods` first. */
        if (db_list_has_token(e->mods, v)) return true;
        if (db_has(e->mods, v))            return true;
        if (e->mod && e->mod[0])
            return db_has(e->mod, v);
        return !Q_stricmp(v, "baseq2");
    case DB_CHIP_TYPE:
        /* Exact-match on the demo-type label produced by
         * DI_TypeLabel ("dm2" / "mvd2" / "?"). The switcher only
         * ever stores one of those two strings, so exact compare
         * is the right test. */
        return !Q_stricmp(DI_TypeLabel(e->type), v);
    default:
        return true;
    }
}

static bool db_entry_passes(const di_entry_t *e)
{
    /* `cl_demo_browser_show_broken` now gates BOTH DI_FLAG_BROKEN
     * (unreadable) and DI_FLAG_PARTIAL (playable but metadata
     * was incomplete). A single toggle keeps the product surface
     * small — the user's mental model is "hide weird rows". */
    if (!cl_demo_browser_show_broken ||
        cl_demo_browser_show_broken->integer == 0) {
        if (e->flags & (DI_FLAG_BROKEN | DI_FLAG_PARTIAL))
            return false;
    }

    /* Packed / container entries are hidden by default so the
     * browser feels like "my demo library" rather than "everything
     * the engine FS can see". `cl_demo_browser_show_packed` opts
     * them in. */
    if (e->flags & DI_FLAG_PACKED) {
        if (!cl_demo_browser_show_packed ||
            cl_demo_browser_show_packed->integer == 0)
            return false;
    }

    /* Structured-search chips AND with everything else. */
    for (int i = 0; i < DB_CHIP_COUNT; i++) {
        if (!db_entry_matches_chip(e, i))
            return false;
    }

    for (int i = 0; i < db_query.free.n_terms; i++) {
        if (!db_entry_matches_free(e, db_query.free.terms[i]))
            return false;
    }
    for (int i = 0; i < db_query.n_keys; i++) {
        if (!db_entry_matches_keyterm(e, &db_query.keys[i]))
            return false;
    }
    return true;
}

/* Suggestion list builder — walks every entry in the central index
 * and collects unique values for the given chip kind. Used when the
 * user opens a chip dropdown; list is sorted alphabetically and
 * de-duplicated. Empty values are skipped so "unknown" / broken
 * entries don't pollute the dropdown. */
static int db_suggest_cmp(const void *a, const void *b)
{
    return Q_stricmp((const char *)a, (const char *)b);
}

static void db_suggest_add(const char *s)
{
    if (!s || !*s) return;
    if (db_suggest_count >= DB_SUGGEST_MAX) return;
    /* Linear scan — suggestion list is typically tiny relative to
     * filesystem round trips that built the index. */
    for (int i = 0; i < db_suggest_count; i++) {
        if (!Q_stricmp(db_suggest_vals[i], s))
            return;
    }
    Q_strlcpy(db_suggest_vals[db_suggest_count++], s,
              DB_SUGGEST_VAL_MAX);
}

/* Split a comma-joined value and add each token individually — used
 * for the players field so every name becomes its own suggestion. */
static void db_suggest_add_csv(const char *s)
{
    if (!s || !*s) return;
    const char *p = s;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        if (n > 0 && n < DB_SUGGEST_VAL_MAX) {
            char tok[DB_SUGGEST_VAL_MAX];
            memcpy(tok, p, n);
            tok[n] = 0;
            db_suggest_add(tok);
        }
        if (!comma) break;
        p = comma + 1;
    }
}

static void db_build_suggestions(int chip_kind)
{
    db_suggest_count = 0;
    int total = DI_EntryCount();
    for (int i = 0; i < total; i++) {
        const di_entry_t *e = DI_GetEntry(i);
        if (!e) continue;
        switch (chip_kind) {
        case DB_CHIP_MAP:
            /* Q2PRO-X 2026-04-28 v2: split aggregate `maps` so
             * multi-map demos contribute every map key. */
            if (e->maps && e->maps[0])
                db_suggest_add_csv(e->maps);
            else
                db_suggest_add(e->map);
            break;
        case DB_CHIP_PLAYER:
            db_suggest_add_csv(e->players);
            break;
        case DB_CHIP_MOD:
            /* v2: split aggregate `mods`. */
            if (e->mods && e->mods[0])
                db_suggest_add_csv(e->mods);
            else if (e->mod && e->mod[0])
                db_suggest_add(e->mod);
            else
                db_suggest_add("baseq2");
            break;
        default:
            break;
        }
    }
    if (db_suggest_count > 1)
        qsort(db_suggest_vals, db_suggest_count, DB_SUGGEST_VAL_MAX,
              db_suggest_cmp);
}

/* Rebuild the filtered suggestion list from the current filter
 * buffer. Called whenever the filter buffer changes. Empty filter
 * = every entry passes through. */
static void db_dropdown_rebuild_filtered(void)
{
    db_dropdown_filtered_count = 0;
    const char *f = db_dropdown_filter;
    bool empty = !f || !*f;
    for (int i = 0; i < db_suggest_count; i++) {
        if (empty || Q_stristr(db_suggest_vals[i], f)) {
            db_dropdown_filtered[db_dropdown_filtered_count++] = i;
        }
    }
    db_dropdown_scroll = 0;
}

static void db_dropdown_open(int chip_kind)
{
    if (chip_kind < 0 || chip_kind >= DB_CHIP_COUNT) return;
    db_dropdown_chip = chip_kind;
    db_dropdown_scroll = 0;
    db_dropdown_hover = -1;
    db_dropdown_filter[0] = 0;
    db_dropdown_filter_len = 0;
    db_build_suggestions(chip_kind);
    db_dropdown_rebuild_filtered();
}

static void db_dropdown_close(void)
{
    db_dropdown_chip          = -1;
    db_dropdown_hover         = -1;
    db_suggest_count          = 0;
    db_dropdown_filter[0]     = 0;
    db_dropdown_filter_len    = 0;
    db_dropdown_filtered_count = 0;
}

static void db_filter_reserve(int need)
{
    if (need <= db_filter_cap) return;
    int cap = db_filter_cap ? db_filter_cap : 128;
    while (cap < need) cap *= 2;
    db_filter = Z_Realloc(db_filter, cap * sizeof(int));
    db_filter_cap = cap;
}

/* ------------------------------------------------------------------ */
/* Sort comparator                                                     */
/* ------------------------------------------------------------------ */

static int db_sort_compare(const void *a, const void *b)
{
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    const di_entry_t *e1 = DI_GetEntry(ia);
    const di_entry_t *e2 = DI_GetEntry(ib);
    if (!e1 || !e2) return 0;

    int r = 0;
    switch (db_sort_col) {
    case DB_SORT_FILENAME:
        r = Q_stricmp(e1->filename ? e1->filename : "",
                      e2->filename ? e2->filename : "");
        break;
    case DB_SORT_TYPE:
        r = Q_stricmp(DI_TypeLabel(e1->type), DI_TypeLabel(e2->type));
        break;
    case DB_SORT_MAP:
        r = Q_stricmp(e1->map ? e1->map : "",
                      e2->map ? e2->map : "");
        break;
    case DB_SORT_POV:
        r = Q_stricmp(e1->pov ? e1->pov : "",
                      e2->pov ? e2->pov : "");
        break;
    case DB_SORT_MOD: {
        const char *m1 = (e1->mod && e1->mod[0]) ? e1->mod : "baseq2";
        const char *m2 = (e2->mod && e2->mod[0]) ? e2->mod : "baseq2";
        r = Q_stricmp(m1, m2);
        break;
    }
    case DB_SORT_SIZE:
        if      (e1->size < e2->size) r = -1;
        else if (e1->size > e2->size) r =  1;
        break;
    case DB_SORT_DATE:
        if      (e1->mtime < e2->mtime) r = -1;
        else if (e1->mtime > e2->mtime) r =  1;
        break;
    default:
        break;
    }

    r *= db_sort_dir;

    /* Stabilise by filename when the primary key ties — prevents row
     * shuffle between filter rebuilds. */
    if (r == 0) {
        r = Q_stricmp(e1->filename ? e1->filename : "",
                      e2->filename ? e2->filename : "");
    }
    return r;
}

/* Remember the filesystem path of the currently-selected entry before
 * sorting / re-filtering so we can re-locate the same entry after the
 * order changes. Empty when nothing was selected. */
/* Capture / restore selection by RAW DI path so the browser can
 * survive view rebuilds (tab switch, search edit, sort change,
 * favorites change, index refresh) without losing the user's
 * highlighted row.  Operates over view rows so tree views with
 * mixed group/demo entries Just Work. */
static void db_capture_selected_path(char *out, size_t outsz)
{
    out[0] = 0;
    const di_entry_t *e = db_view_demo(db_selected);
    if (!e || !e->path) return;
    Q_strlcpy(out, e->path, outsz);
}

/* Helper: pick the first demo row in the current view, or -1 if
 * the view has no demo rows (only groups). Used as the "fallback"
 * selection target after a rebuild that removed the previously
 * selected row. */
static int db_view_first_demo_row(void)
{
    for (int i = 0; i < db_view_row_count; i++)
        if (db_view_rows[i].type == DB_ROW_DEMO) return i;
    return -1;
}

static void db_restore_selected_path(const char *path)
{
    if (!path || !*path) {
        db_selected = db_view_first_demo_row();
        if (db_selected < 0 && db_view_row_count > 0)
            db_selected = 0;     /* fall back to first row even if it's a group */
        db_scroll = 0;
        return;
    }
    for (int i = 0; i < db_view_row_count; i++) {
        if (db_view_rows[i].type != DB_ROW_DEMO) continue;
        const di_entry_t *e = DI_GetEntry(db_view_rows[i].entry_index);
        if (e && e->path && !FS_pathcmp(e->path, path)) {
            db_selected = i;
            int max_rows = (db_list_h - db_row_h) / db_row_h;
            if (max_rows < 1) max_rows = 1;
            if (db_selected < db_scroll)
                db_scroll = db_selected;
            else if (db_selected >= db_scroll + max_rows)
                db_scroll = db_selected - max_rows + 1;
            return;
        }
    }
    db_selected = db_view_first_demo_row();
    if (db_selected < 0 && db_view_row_count > 0) db_selected = 0;
    db_scroll = 0;
}

/* Apply the current free-text query AND chip filters AND sort order
 * to produce the final db_filter[] indices. Triggered whenever the
 * search buffer, a chip, or the sort state changes. */
static void db_rebuild_filter(void)
{
    char saved[MAX_OSPATH] = "";
    if (db_projection_revision == DI_Revision())
        db_capture_selected_path(saved, sizeof(saved));

    db_parse_query();

    int total = DI_EntryCount();
    db_filter_reserve(total);
    db_filter_count = 0;
    for (int i = 0; i < total; i++) {
        const di_entry_t *e = DI_GetEntry(i);
        if (!e) continue;
        if (db_entry_passes(e)) {
            db_filter[db_filter_count++] = i;
        }
    }

    if (db_filter_count > 1) {
        qsort(db_filter, db_filter_count, sizeof(int), db_sort_compare);
    }

    /* Rebuild the active view rows from the freshly filtered set.
     * Path-keyed selection restore happens AFTER this so the lookup
     * walks the new row layout. */
    db_rebuild_view();

    db_detail_scroll = 0;
    db_search_dirty = false;
    db_projection_revision = DI_Revision();
    db_restore_selected_path(saved);
}

/* ------------------------------------------------------------------ */
/* Geometry / scale helpers                                            */
/* ------------------------------------------------------------------ */

static float db_get_scale(void)
{
    float s = cl_demo_browser_scale ? cl_demo_browser_scale->value : 1.0f;
    /* User explicitly wants the floor this low so the browser can fit
     * a lot of rows on small HUDs. Extremely small values produce an
     * unreadable 1-2 px font but that's the user's call — we just
     * keep it above zero so metrics never collapse. */
    if (s < 0.1f) s = 0.1f;
    if (s > 3.0f) s = 3.0f;
    return s;
}

static void db_update_metrics(void)
{
    float s = db_get_scale();
    db_font_w   = (int)(DB_BASE_FONT_W   * s + 0.5f);
    db_font_h   = (int)(DB_BASE_FONT_H   * s + 0.5f);
    /* Floor only at 1 px so scale 0.1..0.5 really shrinks the font.
     * The unscaled stock conchars render clamps internally, so we
     * just keep the metric sane for layout math. */
    if (db_font_w < 1) db_font_w = 1;
    if (db_font_h < 1) db_font_h = 1;
    /* Per-glyph X advance ≈ 62.5% of cell width.  Iskra glyphs in
     * the source 8x8 atlas have generous left/right padding; at the
     * default scale 1.5 (db_font_w = 12) a full-cell advance leaves
     * ~5 px of empty pixels between adjacent letters.  Stepping by
     * 5/8 of the cell pulls letters back together so the list rows
     * read as words instead of "g a p p e d   l e t t e r s".  The
     * glyph TEXTURE is still rendered at db_font_w to avoid
     * horizontal squish — only the next-glyph X step shrinks. */
    db_advance_w = (db_font_w * 5 + 7) / 8;
    if (db_advance_w < 1) db_advance_w = 1;
    db_row_h    = db_font_h + DB_BASE_ROW_PAD;
    db_header_h = db_font_h + DB_BASE_HEADER_PAD;
    db_search_h = db_font_h + DB_BASE_SEARCH_PAD;
    db_pad      = (int)(DB_BASE_PAD * s + 0.5f);
    if (db_pad  < 2) db_pad  = 2;
    db_grip     = (int)(DB_BASE_GRIP_SIZE * s + 0.5f);
    if (db_grip < 6) db_grip = 6;
    db_min_w    = (int)(DB_BASE_MIN_W * s + 0.5f);
    db_min_h    = (int)(DB_BASE_MIN_H * s + 0.5f);
}

static void db_get_hud_mouse(int *hx, int *hy)
{
    int cw = scr_present.width  > 0 ? scr_present.width  : r_config.width;
    int ch = scr_present.height > 0 ? scr_present.height : r_config.height;
    int cx, cy;
    SCR_WindowToContent(db_mouse_px, db_mouse_py, &cx, &cy);
    if (db_hud_scale_w > 0 && cw > 0) {
        *hx = cx * db_hud_scale_w / cw;
        *hy = cy * db_hud_scale_h / ch;
    } else {
        *hx = cx;
        *hy = cy;
    }
}

/* True when fullscreen mode is active — see cl_demo_browser_fullscreen.
 * Factored out so the layout, input, and chrome-draw paths all agree on
 * the same definition. */
static bool db_fullscreen_on(void)
{
    return cl_demo_browser_fullscreen && cl_demo_browser_fullscreen->integer != 0;
}

static int db_chip_row_h(void)
{
    return db_font_h + 6;
}

static void db_compute_layout(int hud_w, int hud_h)
{
    db_update_metrics();

    db_hud_w = hud_w;
    db_hud_h = hud_h;
    db_hud_scale_w = hud_w;
    db_hud_scale_h = hud_h;

    if (db_fullscreen_on()) {
        db_win_x = 0;
        db_win_y = 0;
        db_win_w = hud_w;
        db_win_h = hud_h;
    } else {
        int w = cl_demo_browser_w ? cl_demo_browser_w->integer : DB_POS_DEFAULT;
        int h = cl_demo_browser_h ? cl_demo_browser_h->integer : DB_POS_DEFAULT;
        int x = cl_demo_browser_x ? cl_demo_browser_x->integer : DB_POS_DEFAULT;
        int y = cl_demo_browser_y ? cl_demo_browser_y->integer : DB_POS_DEFAULT;

        if (w <= 0) w = (hud_w * 88) / 100;
        if (h <= 0) h = (hud_h * 82) / 100;
        if (w < db_min_w) w = db_min_w;
        if (h < db_min_h) h = db_min_h;
        if (w > hud_w)    w = hud_w;
        if (h > hud_h)    h = hud_h;
        db_win_w = w;
        db_win_h = h;

        if (x == DB_POS_DEFAULT) x = (hud_w - db_win_w) / 2;
        if (y == DB_POS_DEFAULT) y = (hud_h - db_win_h) / 2;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x + db_win_w > hud_w) x = hud_w - db_win_w;
        if (y + db_win_h > hud_h) y = hud_h - db_win_h;
        db_win_x = x;
        db_win_y = y;
    }

    db_header_y = db_win_y;

    /* Header buttons laid out right-to-left like the server browser:
     * [X] close, then [gear] settings, then [F] fullscreen. */
    db_close_w = db_font_w * 4;
    db_close_h = db_header_h;
    db_close_x = db_win_x + db_win_w - db_close_w - 2;
    db_close_y = db_win_y + 1;

    db_cfg_w   = db_font_w * 4;
    db_cfg_h   = db_header_h;
    db_cfg_x   = db_close_x - db_cfg_w - 2;
    db_cfg_y   = db_win_y + 1;

    db_fs_w    = db_font_w * 4;
    db_fs_h    = db_header_h;
    db_fs_x    = db_cfg_x - db_fs_w - 2;
    db_fs_y    = db_win_y + 1;

    /* Q2PRO-X Patch-2: "play selected (N)" pill — only
     * rendered / clickable when PL_SelectedCount() > 0.
     * Reserved rect sits left of the [F] fullscreen toggle. */
    /* Q2PRO-X 2026-04-26: widened to 17 cells so the longest RU label
     * "играть выб. (99)" fits without clipping (16 cells worst-case). */
    db_playsel_w = db_font_w * 17;
    db_playsel_h = db_header_h;
    db_playsel_x = db_fs_x - db_playsel_w - 2;
    db_playsel_y = db_win_y + 1;

    /* Q2PRO-X 2026-04-26 follow-up: "Clear selection" button.
     * Only sized when there's a non-empty checkbox set; otherwise
     * width = 0 so mouse hits pass through. Sits left of the play-sel
     * pill so the right-to-left chrome cluster reads
     *   [Clear selection] [play selected (N)] [F] [gear] [X]. */
    if (PL_SelectedCount() > 0) {
        const char *clr_label = db_L_clear_selection();
        db_selclear_w = db_glyph_count(clr_label) * db_font_w + 2 * db_pad;
        db_selclear_h = db_header_h;
        db_selclear_x = db_playsel_x - db_selclear_w - 2;
        db_selclear_y = db_win_y + 1;
    } else {
        db_selclear_w = 0;
        db_selclear_h = 0;
        db_selclear_x = 0;
        db_selclear_y = 0;
    }

    /* Per-row checkbox gutter width used inside the filename
     * column. Squared to row height minus padding, bounded. */
    db_checkbox_w = db_font_w + 2;

    db_search_y = db_win_y + db_header_h + db_pad;
    db_search_x = db_win_x + db_pad;
    db_search_w = db_win_w - 2 * db_pad;
    db_search_clr_w = db_font_w * 3;
    db_search_clr_x = db_search_x + db_search_w - db_search_clr_w;

    /* Tab bar — sits directly under the search row. Compact labels at
     * small browser scales so the row stays one line; full labels when
     * there's room.  The chip row layout follows below it.  */
    db_tab_item_h = db_font_h + db_pad;
    db_tab_y = db_search_y + db_search_h + db_pad / 2;
    {
        int available = db_win_w - 2 * db_pad;
        int full_width = 0;
        for (int t = 0; t < DB_VIEW_COUNT; t++)
            full_width += db_glyph_count(db_L_tab_full(t)) * db_font_w + 2 * db_pad + 2;
        db_tabs_compact = full_width > available;
        int left = db_win_x + db_pad, tx = left, ty = db_tab_y;
        for (int t = 0; t < DB_VIEW_COUNT; t++) {
            const char *label = db_tabs_compact ? db_L_tab_short(t) : db_L_tab_full(t);
            int tw = min(db_glyph_count(label) * db_font_w + 2 * db_pad, available);
            if (tx > left && tx + tw > left + available) {
                tx = left;
                ty += db_tab_item_h + 2;
            }
            db_tab_x[t] = tx;
            db_tab_row_y[t] = ty;
            db_tab_w[t] = tw;
            tx += tw + 2;
        }
        db_tab_h = ty - db_tab_y + db_tab_item_h;
    }

    /* Chip row (Patch 3) directly below the tab bar. */
    int chip_row_y = db_tab_y + db_tab_h + db_pad / 2;
    int chip_h = db_chip_row_h();
    int cx_cursor = db_win_x + db_pad;
    static const int chip_min_glyphs[DB_CHIP_COUNT] = { 18, 22, 18, 18 };
    for (int i = 0; i < DB_CHIP_COUNT; i++) {
        int cw_glyphs = chip_min_glyphs[i];
        int cw_px = cw_glyphs * db_font_w + db_font_w;  /* small pad */
        db_chips[i].x = cx_cursor;
        db_chips[i].y = chip_row_y;
        db_chips[i].w = cw_px;
        db_chips[i].h = chip_h;
        db_chips[i].close_w = db_font_w * 2;
        db_chips[i].close_x = cx_cursor + cw_px - db_chips[i].close_w - 2;
        cx_cursor += cw_px + db_pad;
    }

    /* Library maintenance belongs to the Browser, beside its filters/list. */
    db_index_y = chip_row_y + chip_h + db_pad;
    int check_size = max(9, db_font_h + 2);
    db_index_h = max(db_font_h + db_pad + 2, check_size + 4);
    int max_control_w = max(0, (db_win_w - 3 * db_pad) / 2);
    int glyph_tail = db_font_w - db_advance_w;
    db_index_auto_w = min(max_control_w, db_glyph_count(db_L_index(false, false)) * db_advance_w
                         + glyph_tail + 3 * db_pad + check_size);
    // Reserve the longer refresh label so becoming busy never shifts the buttons.
    int refresh_glyphs = max(db_glyph_count(db_L_index(true, false)), db_glyph_count(db_L_index(true, true)));
    db_index_refresh_w = min(max_control_w, refresh_glyphs * db_advance_w + glyph_tail + 2 * db_pad);
    db_index_auto_x = db_win_x + db_pad;
    db_index_refresh_x = db_index_auto_x + db_index_auto_w + db_pad;
    int body_y = db_index_y + db_index_h + db_pad;
    int body_h = (db_win_y + db_win_h) - body_y - db_row_h - db_pad;
    int body_x = db_win_x + db_pad;
    int body_w = db_win_w - 2 * db_pad;

    bool show_details = cl_demo_browser_show_details &&
                        cl_demo_browser_show_details->integer != 0;

    if (show_details) {
        int list_w = (body_w * 60) / 100;
        if (db_list_w_override > 0) {
            list_w = db_list_w_override;
            int min_list = db_font_w * 20;
            int min_det  = db_font_w * 18;
            if (list_w < min_list)              list_w = min_list;
            if (list_w > body_w - min_det - db_pad)
                list_w = body_w - min_det - db_pad;
            if (list_w < min_list)              list_w = min_list;
        }
        db_list_x = body_x;
        db_list_y = body_y;
        db_list_w = list_w;
        db_list_h = body_h;

        db_detail_x = db_list_x + db_list_w + db_pad;
        db_detail_y = body_y;
        db_detail_w = body_w - db_list_w - db_pad;
        db_detail_h = body_h;
    } else {
        db_list_x = body_x;
        db_list_y = body_y;
        db_list_w = body_w;
        db_list_h = body_h;

        db_detail_x = db_detail_y = db_detail_w = db_detail_h = 0;
    }

    db_list_hdr_y = db_list_y;
    db_list_hdr_h = db_row_h;

    /* Reserve a vertical scrollbar lane at the right edge of the
     * list area (after the Date column). Wide enough to be a
     * comfortable grab target but narrow enough not to crowd the
     * data columns. Track height spans the row area below the
     * header. Thumb size + position are derived from the current
     * scroll/visible/total state further below. */
    int scrollbar_w = db_max(8, db_font_w);
    db_scrollbar_w = scrollbar_w;
    db_scrollbar_x = db_list_x + db_list_w - scrollbar_w - 2;
    db_scrollbar_y = db_list_y + db_list_hdr_h;
    db_scrollbar_h = db_list_h - db_list_hdr_h;

    /* Column widths — same as before, but now also published into
     * db_columns[] so the header-click handler and the sort indicator
     * share the same layout state. Scrollbar lane is reserved out
     * of the available column width so columns stop before it. */
    int col_x_cursor = db_list_x + db_pad / 2;
    int total_w = db_list_w - db_pad - scrollbar_w - 2;
    int w_type = db_font_w * 5;
    int w_size = db_font_w * 7;
    int w_date = db_font_w * 18;
    int w_map  = db_font_w * 10;
    int w_pov  = db_font_w * 12;
    int w_mod  = db_font_w * 10;
    int w_name = total_w - w_type - w_size - w_date - w_map - w_pov - w_mod - 12;
    if (w_name < db_font_w * 12) w_name = db_font_w * 12;

    /* Q2PRO-X 2026-04-26: column labels via locale helpers; glyphs
     * are recomputed per-frame via db_glyph_count() so RU widths stay
     * correct as locale flips. */
    const struct {
        const char   *label;
        db_sort_col_t key;
    } hdr[DB_SORT_COUNT] = {
        /* Q2PRO-X 2026-04-28: db_L_col_primary returns the active
         * tab's grouping dimension name (Date / Mod / Map / POV)
         * in tree views, "filename" elsewhere — the column itself
         * still sorts by filename. */
        { db_L_col_primary(), DB_SORT_FILENAME },
        { db_L_col_map(),      DB_SORT_MAP      },
        { db_L_col_pov(),      DB_SORT_POV      },
        { db_L_col_mod(),      DB_SORT_MOD      },
        { db_L_col_type(),     DB_SORT_TYPE     },
        { db_L_col_size(),     DB_SORT_SIZE     },
        { db_L_col_date(),     DB_SORT_DATE     },
    };
    int col_widths[DB_SORT_COUNT] = { w_name, w_map, w_pov, w_mod, w_type, w_size, w_date };
    /* Apply per-column splitter-drag overrides on top of the computed
     * default; clamp to a minimum usable width so dragging can't
     * collapse a column to zero. */
    int col_min = db_font_w * 4;
    for (int i = 0; i < DB_SORT_COUNT; i++) {
        if (db_col_w_overrides[i] > 0)
            col_widths[i] = db_col_w_overrides[i];
        if (col_widths[i] < col_min) col_widths[i] = col_min;
    }
    for (int i = 0; i < DB_SORT_COUNT; i++) {
        db_columns[i].label    = hdr[i].label;
        db_columns[i].sort_key = hdr[i].key;
        db_columns[i].x        = col_x_cursor;
        db_columns[i].w        = col_widths[i];
        db_columns[i].glyphs   = db_glyph_count(hdr[i].label);
        col_x_cursor += col_widths[i] + 2;
    }

    db_status_y = db_win_y + db_win_h - db_row_h - 2;

    db_visible_rows = db_list_h / db_row_h;
    if (db_visible_rows < 1) db_visible_rows = 1;

    db_grip_x = db_win_x + db_win_w - db_grip;
    db_grip_y = db_win_y + db_win_h - db_grip;
}

static void db_save_geometry(void)
{
    db_cvar_set_int(cl_demo_browser_x, db_win_x);
    db_cvar_set_int(cl_demo_browser_y, db_win_y);
    db_cvar_set_int(cl_demo_browser_w, db_win_w);
    db_cvar_set_int(cl_demo_browser_h, db_win_h);
}

/* ------------------------------------------------------------------ */
/* Draw helpers                                                        */
/* ------------------------------------------------------------------ */

static uint32_t db_color(int r, int g, int b, int a)
{
    if (r < 0)   r = 0;
    if (r > 255) r = 255;
    if (g < 0)   g = 0;
    if (g > 255) g = 255;
    if (b < 0)   b = 0;
    if (b > 255) b = 255;
    if (a < 0)   a = 0;
    if (a > 255) a = 255;
    return MakeColor((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a);
}

/* djb2 string hash — used to derive a deterministic per-value
 * colour tint so the same map name / mod name / player name always
 * renders in the same shade across rows. */
static unsigned db_str_hash(const char *s)
{
    unsigned h = 5381;
    if (s) {
        for (; *s; s++)
            h = ((h << 5) + h) + (unsigned char)*s;
    }
    return h;
}

/* Produce a tinted colour around a base hue by nudging each channel
 * slightly based on the string's hash. Keeps the text readable (base
 * channel min floor) while giving different values noticeably
 * different shades. */
static uint32_t db_tint(const char *s, int br, int bg, int bb)
{
    if (!s || !*s) return db_color(br, bg, bb, 255);
    unsigned h = db_str_hash(s);
    int dr = (int)((h      ) & 0x3F) - 32;    /* -32..+31 */
    int dg = (int)((h >>  6) & 0x3F) - 32;
    int db = (int)((h >> 12) & 0x3F) - 32;
    return db_color(br + dr, bg + dg, bb + db, 255);
}

/* Fixed colour per demo type so .dm2 vs .mvd2 are distinguishable at
 * a glance without relying on the narrow "dm2" / "mvd2" text. */
static uint32_t db_color_for_type(di_type_t t)
{
    switch (t) {
    case DI_TYPE_DM2:  return db_color(210, 175, 130, 255); /* light brown */
    case DI_TYPE_MVD2: return db_color(130, 210, 255, 255); /* cyan       */
    default:           return db_color(200, 200, 200, 255);
    }
}

static int db_effective_alpha_u8(void)
{
    float a = cl_demo_browser_alpha ? cl_demo_browser_alpha->value : 0.85f;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    a *= SCR_OledGetUiAlpha();
    int v = (int)(a * 255.0f + 0.5f);
    if (v < 8) v = 8;
    if (v > 255) v = 255;
    return v;
}

/* ------------------------------------------------------------------ */
/* Q2PRO-X 2026-04-26: CP1251 dual-atlas text rendering                */
/* ------------------------------------------------------------------ */
/* Demo paths and player names can carry Cyrillic UTF-8.  Stock Q2
 * conchars only renders 0x20..0x7E + ASCII alternates (0x80-bit yellow),
 * so e.g. "от" (D0 BE D1 82) drew as "P>Q\x82" mojibake.
 *
 * Mirror of the cvar_browser CP1251 path: lazy-register the Cyrillic-
 * capable atlas `q2prox_console_font` (16x16 grid of 8x8 cells, same
 * shape as the stock conchars so R_DrawCharStretch indexing works
 * unchanged), decode UTF-8 codepoints per glyph cell, route ASCII
 * bytes to the stock atlas and Cyrillic codepoints to the CP1251 atlas.
 * Width / wrap math operates in glyph cells, not bytes — Cyrillic
 * codepoints take 2 UTF-8 bytes but exactly 1 cell.
 *
 * Frag-capture (clipboard / selection text) records the ORIGINAL
 * UTF-8 bytes — the on-screen rendering is independent from the
 * stored fragment text, so copying the path to the clipboard yields
 * proper "demos/Demos от w3st/..." (UTF-8) the user reported as
 * already working. */
static int      db_font_pic_ru;
static bool     db_font_ru_tried;

static int db_cp_to_cp1251(uint32_t cp)
{
    if (cp == 0x0401) return 0xA8;                                  /* Ё  */
    if (cp == 0x0451) return 0xB8;                                  /* ё  */
    if (cp >= 0x0410 && cp <= 0x042F) return 0xC0 + (cp - 0x0410);  /* А..Я */
    if (cp >= 0x0430 && cp <= 0x044F) return 0xE0 + (cp - 0x0430);  /* а..я */
    /* Common Russian typographic punctuation present in the atlas. */
    switch (cp) {
    case 0x2014: return 0x97;   /* — em dash    */
    case 0x2013: return 0x96;   /* – en dash    */
    case 0x00A7: return 0xA7;   /* §            */
    case 0x2026: return 0x85;   /* …            */
    case 0x2018: return 0x91;   case 0x2019: return 0x92;
    case 0x201C: return 0x93;   case 0x201D: return 0x94;
    case 0x201A: return 0x82;   case 0x201E: return 0x84;
    case 0x00AB: return 0xAB;   case 0x00BB: return 0xBB;
    case 0x2022: return 0x95;   case 0x2020: return 0x86;
    case 0x2021: return 0x87;   case 0x00A0: return 0xA0;
    case 0x00A9: return 0xA9;   case 0x00AE: return 0xAE;
    case 0x00B0: return 0xB0;   case 0x00B1: return 0xB1;
    case 0x00B5: return 0xB5;   case 0x00B6: return 0xB6;
    case 0x00B7: return 0xB7;   case 0x2116: return 0xB9;
    case 0x2030: return 0x89;   case 0x2039: return 0x8B;
    case 0x203A: return 0x9B;   case 0x20AC: return 0x88;
    case 0x2122: return 0x99;   case 0x00A4: return 0xA4;
    case 0x00A6: return 0xA6;   case 0x00AC: return 0xAC;
    case 0x00AD: return 0xAD;
    }
    return 0;
}

static void db_ensure_font_ru(void)
{
    if (db_font_ru_tried) return;
    db_font_ru_tried = true;
    db_font_pic_ru   = R_RegisterFont("q2prox_console_font");
}

/* Called on vid_restart so the stale pre-restart handle is cleared.
 * Without this, db_font_ru_tried stays true and db_font_pic_ru holds
 * a handle that no longer maps to any live image after the renderer
 * rebuild — same fix the cvar_browser uses (CB_RegisterMedia). */
void DB_RegisterMedia(void)
{
    db_font_ru_tried = false;
    db_font_pic_ru   = 0;
}

/* ------------------------------------------------------------------ */
/* Q2PRO-X 2026-04-26: Russian chrome label helpers                    */
/* ------------------------------------------------------------------ */
/* Browser-owned chrome (titles, buttons, tab labels, hints, status,
 * console messages) switches to Russian when CL_RussianDisplayEnabled()
 * is true.  Identifiers and user data never go through these helpers:
 *   - file paths, demo filenames (already raw)
 *   - map / mod / player / POV values (already raw)
 *   - dm2 / mvd2 protocol tokens (kept as identifiers)
 *   - keyboard names inside hotkey hints (Enter, Esc, F5, …)
 */

static bool db_lang_is_ru(void)
{
    return CL_RussianDisplayEnabled();
}

static const char *db_L_title(void)
{ return db_lang_is_ru() ? "Q2PRO-X  Браузер демок" : "Q2PRO-X  Demo Browser"; }

static const char *db_L_search_placeholder(void)
{
    return db_lang_is_ru()
        ? "Поиск (текст или map:q2dm1 player:name type:mvd2 mod:opentdm)"
        : "Search  (free-text, or map:q2dm1 player:name type:mvd2 mod:opentdm)";
}

static const char *db_L_play_sel(void)
{ return db_lang_is_ru() ? "играть выб." : "play sel"; }

static const char *db_L_play_sel_fmt(void)
{ return db_lang_is_ru() ? "играть выб. (%d)" : "play sel (%d)"; }

static const char *db_current_mod_label(bool compact)
{
    static char label[160];
    const char *mod = FS_ActiveGame();
    if (!*mod || !Q_stricmp(mod, BASEGAME)) mod = "BaseQ2";
    else if (!Q_stricmp(mod, "opentdm-x")) mod = "OpenTDM-X";
    else if (!Q_stricmp(mod, "opentdm")) mod = "OpenTDM";
    Q_snprintf(label, sizeof(label), db_lang_is_ru()
               ? (compact ? "Текущий (%s)" : "Текущий мод (%s)")
               : (compact ? "Current (%s)" : "Current mod (%s)"), mod);
    return label;
}

static const char *db_L_tab_full(int kind)
{
    bool ru = db_lang_is_ru();
    switch (kind) {
    case DB_VIEW_CURRENT:   return db_current_mod_label(false);
    case DB_VIEW_ALL:       return ru ? "Все"       : "All";
    case DB_VIEW_FAVORITES: return ru ? "Избранное" : "Favorites";
    case DB_VIEW_DATE:      return ru ? "По дате"   : "By Date";
    case DB_VIEW_MOD:       return ru ? "По моду"   : "By Mod";
    case DB_VIEW_MAP:       return ru ? "По карте"  : "By Map";
    case DB_VIEW_POV:       return ru ? "По POV"    : "By POV";
    default:                return "?";
    }
}

static const char *db_L_tab_short(int kind)
{
    bool ru = db_lang_is_ru();
    switch (kind) {
    case DB_VIEW_CURRENT:   return db_current_mod_label(true);
    case DB_VIEW_ALL:       return ru ? "Все"  : "All";
    case DB_VIEW_FAVORITES: return ru ? "Избр" : "Fav";
    case DB_VIEW_DATE:      return ru ? "Дата" : "Date";
    case DB_VIEW_MOD:       return ru ? "Мод"  : "Mod";
    case DB_VIEW_MAP:       return ru ? "Карта" : "Map";
    case DB_VIEW_POV:       return "POV";  /* identifier */
    default:                return "?";
    }
}

/* Chip prefixes — UI literals shown next to each filter chip. */
static const char *db_L_index(bool refresh, bool busy)
{
    if (!refresh)
        return db_lang_is_ru() ? "Автообновление демо" : "Auto-update demo info";
    if (busy)
        return db_lang_is_ru() ? "Обновление..." : "Refreshing...";
    return db_lang_is_ru() ? "Обновить индекс" : "Refresh index";
}

static const char *db_L_chip_map(void)    { return db_lang_is_ru() ? "карта:" : "map:"; }
static const char *db_L_chip_player(void) { return db_lang_is_ru() ? "игрок:" : "player:"; }
static const char *db_L_chip_mod(void)    { return db_lang_is_ru() ? "мод:"   : "mod:"; }
static const char *db_L_chip_type(void)   { return db_lang_is_ru() ? "тип:"   : "type:"; }
static const char *db_L_chip_any(void)    { return db_lang_is_ru() ? "любой"  : "any"; }

static const char *db_L_dropdown_any(void)        { return db_lang_is_ru() ? "(любой)"               : "(any)"; }
static const char *db_L_dropdown_no_values(void)  { return db_lang_is_ru() ? "(нет значений в текущем индексе)" : "(no values in the current index)"; }
static const char *db_L_dropdown_no_match(void)   { return db_lang_is_ru() ? "(нет совпадений)"      : "(no match)"; }
static const char *db_L_dropdown_filter(void)     { return db_lang_is_ru() ? "введите фильтр..."     : "type to filter..."; }

static const char *db_L_col_filename(void) { return db_lang_is_ru() ? "файл"   : "filename"; }
static const char *db_L_col_map(void)      { return db_lang_is_ru() ? "карта"  : "map"; }
static const char *db_L_col_pov(void)      { return "pov"; }   /* identifier */
static const char *db_L_col_mod(void)      { return db_lang_is_ru() ? "мод"    : "mod"; }
static const char *db_L_col_type(void)     { return db_lang_is_ru() ? "тип"    : "type"; }
static const char *db_L_col_size(void)     { return db_lang_is_ru() ? "размер" : "size"; }
static const char *db_L_col_date(void)     { return db_lang_is_ru() ? "дата"   : "date"; }

/* Q2PRO-X 2026-04-28: first-column header label depends on the
 * active tab.  For tree views (By Date / By Mod / By Map / By POV)
 * the leftmost column carries both the group header rows
 * (`baseq2 (405)`, `2026 (401)`) AND the file leaves under them, so
 * calling it "filename" is misleading — the column is really the
 * grouping dimension for that view.  Defaults to the legacy
 * "filename" / "файл" label on All / Favorites where the column
 * is exclusively filenames. */
static const char *db_L_col_primary(void)
{
    switch (db_view_kind) {
    case DB_VIEW_DATE: return db_L_col_date();
    case DB_VIEW_MOD:  return db_L_col_mod();
    case DB_VIEW_MAP:  return db_L_col_map();
    case DB_VIEW_POV:  return db_L_col_pov();
    default:           return db_L_col_filename();
    }
}

static const char *db_L_add_to_fav(void)        { return db_lang_is_ru() ? "В избранное" : "Add to Fav"; }
/* Q2PRO-X 2026-04-26 follow-up: longer/clearer remove labels per PO. */
static const char *db_L_remove_fav(void)        { return db_lang_is_ru() ? "Убрать из избранного"   : "Remove from Fav"; }
static const char *db_L_add_to_fav_fmt(void)    { return db_lang_is_ru() ? "В избранное (%d)"        : "Add to Fav (%d)"; }
static const char *db_L_remove_fav_fmt(void)    { return db_lang_is_ru() ? "Убрать из избранного (%d)" : "Remove from Fav (%d)"; }
static const char *db_L_clear_selection(void)   { return db_lang_is_ru() ? "Снять выделение" : "Clear selection"; }

static const char *db_L_field_path(void)    { return db_lang_is_ru() ? "путь:"   : "path:"; }
static const char *db_L_field_type(void)    { return db_lang_is_ru() ? "тип:"    : "type:"; }
static const char *db_L_field_size(void)    { return db_lang_is_ru() ? "размер:" : "size:"; }
static const char *db_L_field_date(void)    { return db_lang_is_ru() ? "дата:"   : "date:"; }
static const char *db_L_field_map(void)     { return db_lang_is_ru() ? "карта:"  : "map:"; }
static const char *db_L_field_pov(void)     { return "POV:"; }    /* identifier */
static const char *db_L_field_mod(void)     { return db_lang_is_ru() ? "мод:"    : "mod:"; }
static const char *db_L_field_players(void) { return db_lang_is_ru() ? "игроки:" : "players:"; }
/* Q2PRO-X 2026-04-28 v2 detail-pane labels for aggregate keys.
 * `POV keys` uses `POV:` in RU because POV is project lexicon and
 * adding a separate Russian word here would clash with the
 * existing single-value `POV` row. */
static const char *db_L_field_maps(void)     { return db_lang_is_ru() ? "карты:"     : "maps:"; }
static const char *db_L_field_mods(void)     { return db_lang_is_ru() ? "моды:"      : "mods:"; }
static const char *db_L_field_pov_keys(void) { return db_lang_is_ru() ? "POV:"       : "POV keys:"; }
static const char *db_L_field_segments(void) { return db_lang_is_ru() ? "сегменты:"  : "segments:"; }

static const char *db_L_unknown(void)       { return db_lang_is_ru() ? "(неизвестно)"   : "(unknown)"; }
static const char *db_L_none(void)          { return db_lang_is_ru() ? "(нет)"          : "(none)"; }
static const char *db_L_no_demo(void)       { return db_lang_is_ru() ? "(демо не выбрано)" : "(no demo selected)"; }

static const char *db_L_warn_unreadable(void)
{
    return db_lang_is_ru()
        ? "[unreadable] файл не удалось открыть или в нем нет читаемого первого сообщения"
        : "[unreadable] the file could not be opened or had no readable first message";
}

static const char *db_L_warn_partial(void)
{
    return db_lang_is_ru()
        ? "[partial] демка играется, но часть метаданных не прочиталась из заголовка - "
          "нажми Enter, чтобы попробовать запустить; недостающие поля могут "
          "заполниться после старта"
        : "[partial] playable, but some metadata fields couldn't be parsed from the "
          "header - press Enter to try playing it anyway; missing fields may "
          "fill in automatically once playback starts";
}

static const char *db_L_warn_packed(void)
{
    return db_lang_is_ru()
        ? "[packed] источник внутри engine pack/container - видно потому что "
          "включен cl_demo_browser_show_packed"
        : "[packed] source lives inside an engine pack / container - visible because "
          "cl_demo_browser_show_packed is on";
}

static const char *db_L_hotkeys(void)
{
    return db_lang_is_ru()
        ? "[ Enter = играть ]  [ R = перескан ]  [ F5 = обновить ]  [ Esc = закрыть ]"
        : "[ Enter = play ]  [ R = rebuild ]  [ F5 = refresh ]  [ Esc = close ]";
}

static const char *db_L_collapse_hint(void)
{ return db_lang_is_ru() ? "[ Enter / Left = свернуть ]" : "[ Enter / Left = collapse ]"; }
static const char *db_L_expand_hint(void)
{ return db_lang_is_ru() ? "[ Enter / Right = раскрыть ]" : "[ Enter / Right = expand ]"; }

static const char *db_L_rebuilding_suffix(void)
{ return db_lang_is_ru() ? " [перескан...]" : " [rebuilding...]"; }

static const char *db_L_missing_map_fmt(void)
{
    return db_lang_is_ru()
        ? "Карта \"%s\" не найдена - положи %s.bsp в baseq2/maps/ "
          "(или maps/ текущего мода) и попробуй снова."
        : "Map \"%s\" not found - put %s.bsp into baseq2/maps/ "
          "(or the current mod's maps/) and try again.";
}

/* Console messages for favorite add/remove. The mixed verb pattern
 * (`added`/`removed`) is split here so each locale gets natural
 * inflection. */
static const char *db_L_fav_added_word(void)   { return db_lang_is_ru() ? "добавлено" : "added"; }
static const char *db_L_fav_removed_word(void) { return db_lang_is_ru() ? "убрано"    : "removed"; }
static const char *db_L_fav_log_fmt(void)
{ return db_lang_is_ru() ? "Избранное: %s %d демо.\n" : "Favorites: %s %d demo%s.\n"; }
static const char *db_L_fav_removed_fmt(void)
{ return db_lang_is_ru() ? "Избранное: убрано %d демо.\n" : "Favorites: removed %d demo%s.\n"; }
static const char *db_L_fav_count_plural(int n)
{ return db_lang_is_ru() ? "" : (n == 1 ? "" : "s"); }

/* Glyph-cell count for a UTF-8 string.  ASCII bytes count 1; valid
 * UTF-8 multi-byte clusters count 1; isolated continuation bytes
 * count 1 (we render them as a fallback '?' to stay non-crashy). */
static int db_glyph_count(const char *s)
{
    if (!s) return 0;
    int n = 0;
    const char *p = s;
    while (*p) {
        if ((uint8_t)*p < 0x80) p++;
        else                    (void)UTF8_ReadCodePoint(&p);
        n++;
    }
    return n;
}

/* Draw `s` as a sequence of glyph cells starting at (x,y). Stops
 * after `max_glyphs` cells.  Returns the x position past the last
 * drawn cell.  Caller owns R_SetColor / R_SetAlpha.
 *
 * Q2PRO-X 2026-04-26: when cl_browser_font_mode=1 and the Iskra atlas
 * is registered, replace per-byte conchars/CP1251 dual-atlas draws
 * with Iskra fixed-cell draws at db_font_w x db_font_h.  Cell stride
 * preserved so the cell-indexed selection / UTF-8 copy mapping in
 * db_copy_selection stays exact (cell offsets translate to UTF-8 byte
 * ranges by codepoint walking, identical to legacy). */
static int db_draw_glyphs(int x, int y, int max_glyphs,
                          const char *s, int font_ascii)
{
    if (!s || !*s || max_glyphs <= 0) return x;
    db_ensure_font_ru();
    bool modern = IFaceFont_BrowserEnabled();
    const char *p = s;
    int drawn = 0;
    while (*p && drawn < max_glyphs) {
        uint8_t c0 = (uint8_t)*p;
        if (c0 < 0x80) {
            if (modern)
                IFaceFont_DrawByteSized(x, y, c0, db_font_w, db_font_h,
                                        font_ascii);
            else
                R_DrawCharStretch(x, y, db_font_w, db_font_h, 0, c0,
                                  font_ascii);
            p++;
        } else {
            uint32_t cp = UTF8_ReadCodePoint(&p);
            int cell = db_cp_to_cp1251(cp);
            if (!cell) cell = '?';
            if (modern) {
                IFaceFont_DrawByteSized(x, y, cell, db_font_w, db_font_h,
                                        font_ascii);
            } else if (db_font_pic_ru) {
                R_DrawCharStretch(x, y, db_font_w, db_font_h, 0,
                                  cell, db_font_pic_ru);
            } else {
                R_DrawCharStretch(x, y, db_font_w, db_font_h, 0, c0,
                                  font_ascii);
            }
        }
        x += db_advance_w;
        drawn++;
    }
    return x;
}

static void db_draw_text(int x, int y, int max_w, const char *s,
                         uint32_t color, int font_pic)
{
    if (!s || !*s) return;
    int max_chars = max_w / db_advance_w;
    if (max_chars <= 0) return;

    R_SetColor(color);

    /* Truncate by glyph cells (not bytes) so a Cyrillic name doesn't
     * get mid-codepoint sliced.  When the string fits, draw it whole.
     * When it overflows, take (max_chars - 3) glyphs of source and
     * append "..."; if max_chars < 3 just take whatever fits. */
    int total = db_glyph_count(s);
    if (total <= max_chars) {
        db_draw_glyphs(x, y, max_chars, s, font_pic);
    } else if (max_chars > 3) {
        int take = max_chars - 3;
        int gx = db_draw_glyphs(x, y, take, s, font_pic);
        /* Q2PRO-X 2026-04-26: ellipsis joins the chrome glyph path so
         * dots render in Iskra in modern mode (consistent with the
         * truncated text). */
        gx = db_draw_glyphs(gx, y, 3, "...", font_pic);
    } else {
        db_draw_glyphs(x, y, max_chars, s, font_pic);
    }

    R_ClearColor();
    R_SetAlpha(1.0f);
}

/* Draw a text span into [x, x+max_w], wrapping at whitespace so long
 * paths / player lists don't get ellipsis-truncated. Single words
 * longer than the column still get hard-broken mid-word so they
 * always fit. Returns the y position of the line AFTER the last
 * wrapped row — caller uses that to stack the next field.
 *
 * Draws raw characters (no recursion into db_draw_text) so the line
 * is rendered exactly once per wrap row without the ellipsis logic.
 */
static int db_draw_wrapped(int x, int y, int max_w, const char *s,
                           uint32_t color, int font_pic)
{
    if (!s || !*s) return y + db_row_h;
    int max_chars = max_w / db_font_w;
    if (max_chars <= 0) return y + db_row_h;

    R_SetColor(color);
    const char *p = s;
    int cy = y;

    while (*p) {
        /* Skip any leading whitespace on this line. */
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        /* Q2PRO-X 2026-04-26: greedy-fit by GLYPH cells, not bytes.
         * Cyrillic UTF-8 takes 2 bytes per cell — the prior
         * byte-indexed loop produced spurious mid-line wraps and
         * mojibake whenever the path contained Cyrillic.  Track
         * byte and glyph offsets as two parallel quantities; the
         * fragment capture below stores the original UTF-8 byte
         * range so clipboard copy still yields correct UTF-8. */
        int       glyphs        = 0;
        int       last_space_b  = -1;   /* byte offset of last space */
        int       last_space_g  = 0;    /* glyph count up to last space */
        const char *q = p;
        while (*q && glyphs < max_chars) {
            uint8_t c0 = (uint8_t)*q;
            if (c0 == ' ' || c0 == '\t') {
                last_space_b = (int)(q - p);
                last_space_g = glyphs;
            }
            if (c0 < 0x80) q++;
            else           (void)UTF8_ReadCodePoint(&q);
            glyphs++;
        }
        int chunk_bytes  = (int)(q - p);
        int chunk_glyphs = glyphs;
        if (*q && last_space_b > 0 && last_space_g < chunk_glyphs) {
            chunk_bytes  = last_space_b;
            chunk_glyphs = last_space_g;
        }
        if (chunk_glyphs <= 0) {
            /* No whitespace and span exceeds width — hard-break. */
            chunk_bytes  = (int)(q - p);
            chunk_glyphs = glyphs;
        }

        db_draw_glyphs(x, cy, chunk_glyphs, p, font_pic);

        /* Record a fragment for this rendered line while capture is
         * on.  Stores RAW UTF-8 byte range from the source string
         * so clipboard copy preserves Cyrillic correctly.  glyph_count
         * is the visible cell count for hit-testing; the byte length
         * may exceed it for multi-byte clusters.
         *
         * Q2PRO-X 2026-04-26 (codepoint-safe capture): walk codepoints
         * in lockstep with the cell counter so the stored fr->text
         * always ends on a UTF-8 codepoint boundary, even when a very
         * long fragment exceeds DB_FRAG_TEXT_MAX (small browser scale,
         * fullscreen geometry, very long Cyrillic path).  fr->glyph_count
         * is set to the COMPLETE-codepoint count actually stored —
         * never overstates relative to fr->text. Mirrors the cvar_browser
         * capture loop. */
        if (db_frag_capture && db_frag_count < DB_MAX_FRAGS) {
            db_frag_t *fr = &db_frags[db_frag_count++];
            fr->x = x;
            fr->y = cy;
            int gc = 0, bc = 0;
            const char *pp = p;
            while (*pp && gc < chunk_glyphs && bc < DB_FRAG_TEXT_MAX - 1) {
                const char *prev = pp;
                if ((uint8_t)*pp < 0x80) pp++;
                else                     (void)UTF8_ReadCodePoint(&pp);
                int nb = (int)(pp - prev);
                if (bc + nb >= DB_FRAG_TEXT_MAX)
                    break;
                memcpy(fr->text + bc, prev, nb);
                bc += nb;
                gc++;
            }
            fr->text[bc]    = 0;
            fr->glyph_count = gc;
        }

        cy += db_row_h;
        p += chunk_bytes;
        /* Skip the space we wrapped at so the next line starts clean. */
        if (*p == ' ' || *p == '\t') p++;
    }

    R_ClearColor();
    R_SetAlpha(1.0f);
    return cy;
}

/* Clear any active selection + latched selection state. Called
 * whenever the underlying fragment set changes (selected demo
 * changes, panel hidden, etc.) so stale (frag, glyph) indices
 * never refer into a recycled fragment array. */
static void db_clear_selection(void)
{
    db_sel_active    = false;
    db_sel_has       = false;
    db_sel_anc_frag  = db_sel_anc_glyph = 0;
    db_sel_foc_frag  = db_sel_foc_glyph = 0;
}

/* Map HUD-space (mx, my) to the closest (fragment, glyph_offset)
 * pair in the currently captured fragment table. Returns false
 * only when no fragments exist at all — otherwise it finds the
 * best match even when the click is outside any fragment's exact
 * bounds, so click-drag selection on gaps still produces a sane
 * anchor/focus. */
static bool db_hit_frag(int mx, int my, int *out_frag, int *out_glyph)
{
    if (db_frag_count == 0)
        return false;

    int best_frag = -1;
    int best_dist = INT_MAX;
    for (int i = 0; i < db_frag_count; i++) {
        int fy     = db_frags[i].y;
        int fy_bot = fy + db_row_h;
        /* Restrict to fragments inside the detail pane. */
        if (fy_bot <= db_detail_y || fy >= db_detail_y + db_detail_h)
            continue;
        int dy = (my < fy) ? (fy - my) :
                 (my >= fy_bot ? my - fy_bot + 1 : 0);
        if (dy < best_dist) {
            best_dist = dy;
            best_frag = i;
        }
    }
    if (best_frag < 0)
        return false;

    /* Within fragments sharing the same y, pick the one closest
     * to mx on the x-axis. */
    int row_y        = db_frags[best_frag].y;
    int best_x_dist  = INT_MAX;
    int best_row     = best_frag;
    for (int i = 0; i < db_frag_count; i++) {
        if (db_frags[i].y != row_y)
            continue;
        int fx       = db_frags[i].x;
        int fx_right = fx + db_frags[i].glyph_count * db_font_w;
        int dx = (mx < fx) ? (fx - mx) :
                 (mx >= fx_right ? mx - fx_right + 1 : 0);
        if (dx < best_x_dist) {
            best_x_dist = dx;
            best_row    = i;
        }
    }

    *out_frag = best_row;
    const db_frag_t *f = &db_frags[best_row];
    int g = (mx - f->x + db_font_w / 2) / db_font_w;
    if (g < 0)             g = 0;
    if (g > f->glyph_count) g = f->glyph_count;
    *out_glyph = g;
    return true;
}

/* Return normalised (anchor ≤ focus) selection bounds. Returns
 * false when the selection is empty. */
static bool db_sel_range(int *a_frag, int *a_glyph,
                         int *f_frag, int *f_glyph)
{
    if (!db_sel_has && !db_sel_active)
        return false;
    bool ordered = (db_sel_anc_frag < db_sel_foc_frag)
                || (db_sel_anc_frag == db_sel_foc_frag
                    && db_sel_anc_glyph <= db_sel_foc_glyph);
    if (ordered) {
        *a_frag  = db_sel_anc_frag;  *a_glyph = db_sel_anc_glyph;
        *f_frag  = db_sel_foc_frag;  *f_glyph = db_sel_foc_glyph;
    } else {
        *a_frag  = db_sel_foc_frag;  *a_glyph = db_sel_foc_glyph;
        *f_frag  = db_sel_anc_frag;  *f_glyph = db_sel_anc_glyph;
    }
    if (*a_frag == *f_frag && *a_glyph == *f_glyph)
        return false;
    return true;
}

/* Paint semi-transparent highlight rectangles over the currently
 * selected glyphs. Called after the detail-pane text is drawn so
 * it reads as a selection overlay. */
static void db_draw_selection_highlights(uint32_t a8)
{
    (void)a8;
    int a_frag, a_glyph, f_frag, f_glyph;
    if (!db_sel_range(&a_frag, &a_glyph, &f_frag, &f_glyph))
        return;

    uint32_t hl = MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, db_color(60, 120, 210, 110));
    for (int i = a_frag; i <= f_frag && i < db_frag_count; i++) {
        const db_frag_t *fr = &db_frags[i];
        int g_start = (i == a_frag) ? a_glyph : 0;
        int g_end   = (i == f_frag) ? f_glyph : fr->glyph_count;
        if (g_start >= g_end)
            continue;
        int hx = fr->x + g_start * db_font_w;
        int hw = (g_end - g_start) * db_font_w;
        R_DrawFill32(hx, fr->y, hw, db_row_h, hl);
    }
}

/* Copy the current selection (or the whole detail pane text, if
 * called via Ctrl+A → Ctrl+C) to the system clipboard. Fragments
 * on different y rows are separated with '\n' so the paste
 * preserves layout.
 *
 * Q2PRO-X 2026-04-26 (review-tail P0 fix): glyph offsets in the
 * selection state (`a_glyph`, `f_glyph`) are CELL counts, while
 * `fr->text` holds raw UTF-8 bytes — for Cyrillic 1 cell = 2 bytes.
 * The previous byte-indexed memcpy path could (a) start the copy
 * mid-codepoint (offsetting `fr->text + g_start` by a glyph count
 * instead of a byte count), and (b) clip to the buffer mid-codepoint
 * on overflow.  Walk codepoints in lockstep with the glyph counter:
 * skip g_start cells, copy g_end-g_start cells, leave 4-byte
 * headroom (max UTF-8 codepoint length) on the buffer so the clip
 * always lands on a clean boundary.  Mirrors the cvar_browser
 * implementation byte-for-byte.  */
static void db_copy_selection_text(void)
{
    if (!db_sel_has || db_frag_count == 0)
        return;
    if (!vid || !vid->set_clipboard_data)
        return;

    int a_frag, a_glyph, f_frag, f_glyph;
    if (!db_sel_range(&a_frag, &a_glyph, &f_frag, &f_glyph))
        return;

    char buf[4096];
    int  buf_len = 0;
    int  prev_y  = -1;

    for (int i = a_frag; i <= f_frag && i < db_frag_count; i++) {
        const db_frag_t *fr = &db_frags[i];
        int g_start = (i == a_frag) ? a_glyph : 0;
        int g_end   = (i == f_frag) ? f_glyph : fr->glyph_count;
        if (g_start >= g_end)
            continue;

        if (prev_y >= 0 && fr->y != prev_y && buf_len < (int)sizeof(buf) - 1)
            buf[buf_len++] = '\n';
        prev_y = fr->y;

        /* Walk UTF-8 codepoints: skip g_start, then copy g_end-g_start. */
        const char *p = fr->text;
        int g = 0;
        while (*p && g < g_start) {
            if ((uint8_t)*p < 0x80) p++;
            else                    (void)UTF8_ReadCodePoint(&p);
            g++;
        }
        int remaining = g_end - g_start;
        while (*p && remaining > 0 && buf_len < (int)sizeof(buf) - 4) {
            const char *prev_p = p;
            if ((uint8_t)*p < 0x80) p++;
            else                    (void)UTF8_ReadCodePoint(&p);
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
        vid->set_clipboard_data(buf);
}

/* Select every glyph in every captured fragment (Ctrl+A). Leaves
 * selection finalised (not dragging) so a follow-up Ctrl+C
 * flushes the full text. */
static void db_select_all(void)
{
    if (db_frag_count == 0)
        return;
    db_sel_anc_frag  = 0;
    db_sel_anc_glyph = 0;
    db_sel_foc_frag  = db_frag_count - 1;
    db_sel_foc_glyph = db_frags[db_sel_foc_frag].glyph_count;
    db_sel_has       = true;
    db_sel_active    = false;
}

static bool db_point_in(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* ------------------------------------------------------------------ */
/* Format helpers (size, date)                                         */
/* ------------------------------------------------------------------ */

static void db_format_size(char *buf, size_t bufsz, int64_t n)
{
    if (n >= 1024 * 1024 * 1024) {
        Q_snprintf(buf, bufsz, "%.1fG", n / (1024.0 * 1024.0 * 1024.0));
    } else if (n >= 1024 * 1024) {
        Q_snprintf(buf, bufsz, "%.1fM", n / (1024.0 * 1024.0));
    } else if (n >= 1024) {
        Q_snprintf(buf, bufsz, "%.1fK", n / 1024.0);
    } else {
        Q_snprintf(buf, bufsz, "%lldB", (long long)n);
    }
}

static void db_format_mtime(char *buf, size_t bufsz, int64_t mtime)
{
    time_t t = (time_t)mtime;
    struct tm *tm = mtime > 0 ? localtime(&t) : NULL;
    if (!tm) {
        Q_strlcpy(buf, "???", bufsz);
        return;
    }
    strftime(buf, bufsz, "%Y-%m-%d %H:%M", tm);
}

/* ------------------------------------------------------------------ */
/* Draw                                                                */
/* ------------------------------------------------------------------ */

/* Draw a chip button (map/player/mod filter pill). When the chip has
 * a value, it also renders a small [x] suffix that clears the chip.
 * The chip itself is hover-highlighted so it reads as a clickable
 * control. */
static void db_draw_chip(int kind, int hx, int hy, uint32_t a8,
                         int font_pic)
{
    const char *label;
    switch (kind) {
    case 0: label = db_L_chip_map();    break;
    case 1: label = db_L_chip_player(); break;
    case 2: label = db_L_chip_mod();    break;
    case 3: label = db_L_chip_type();   break;
    default: label = "?:"; break;
    }
    db_chip_t *c = &db_chips[kind];
    bool hover = db_point_in(hx, hy, c->x, c->y, c->w, c->h);
    bool has   = c->value[0] != 0;

    uint32_t bg = has
        ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(55, 90, 140, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(35, 60,  95, a8)))
        : (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(40, 50,  72, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(22, 30,  50, a8)));
    R_DrawFill32(c->x, c->y, c->w, c->h, bg);
    R_DrawFill32(c->x, c->y + c->h - 1, c->w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(80, 110, 150, a8)));

    char line[128];
    /* Q2PRO-X 2026-04-26: chip prefix + value.  Value (`c->value`) is
     * a search token typed by the user — passed raw; only the prefix
     * and the "(any)" placeholder are localized. */
    Q_snprintf(line, sizeof(line), " %s %s", label,
               has ? c->value : db_L_chip_any());
    uint32_t fg = has ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 235, 255, 255))
                      : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(160, 170, 200, 255));
    db_draw_text(c->x + 2, c->y + (c->h - db_font_h) / 2,
                 c->w - (has ? c->close_w + 4 : 2),
                 line, fg, font_pic);

    if (has) {
        bool xhover = db_point_in(hx, hy, c->close_x, c->y,
                                  c->close_w, c->h);
        db_draw_text(c->close_x, c->y + (c->h - db_font_h) / 2,
                     c->close_w,
                     "[x]",
                     xhover ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, db_color(240, 160, 140, 255))
                            : MenuColors_Get(MENU_COLOR_WINDOW_ERROR, db_color(180, 130, 120, 255)),
                     font_pic);
    }
}

/* Draw the chip dropdown panel when one is open. The panel is a
 * filter input row at the top plus a vertically-scrollable list of
 * entries that match the filter as a case-insensitive substring.
 * Clicking an entry sets the chip, clicking "(any)" clears it;
 * typing filters the list in real time. */
static void db_draw_dropdown(int hx, int hy, uint32_t a8, int font_pic)
{
    if (db_dropdown_chip < 0) return;

    db_chip_t *c = &db_chips[db_dropdown_chip];
    int row_h       = db_row_h;
    int filter_h    = db_row_h;
    int body_rows   = db_max(5, db_min(14, db_dropdown_filtered_count + 1));
    int panel_h     = filter_h + body_rows * row_h + 4;
    int panel_w     = db_max(c->w, db_font_w * 26);
    int panel_x     = c->x;
    int panel_y     = c->y + c->h;

    if (panel_x + panel_w > db_win_x + db_win_w - 4)
        panel_x = db_win_x + db_win_w - panel_w - 4;
    if (panel_y + panel_h > db_win_y + db_win_h - 4)
        panel_y = c->y - panel_h;

    db_dropdown_x = panel_x;
    db_dropdown_y = panel_y;
    db_dropdown_w = panel_w;
    db_dropdown_h = panel_h;

    R_DrawFill32(panel_x, panel_y, panel_w, panel_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, db_color(14, 18, 28, a8)));
    R_DrawFill32(panel_x, panel_y, panel_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(90, 120, 160, a8)));
    R_DrawFill32(panel_x, panel_y + panel_h - 1, panel_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(90, 120, 160, a8)));
    R_DrawFill32(panel_x, panel_y, 1, panel_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(90, 120, 160, a8)));
    R_DrawFill32(panel_x + panel_w - 1, panel_y, 1, panel_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(90, 120, 160, a8)));

    /* Filter input row. Always focused while dropdown is open. */
    {
        int fy = panel_y + 2;
        R_DrawFill32(panel_x + 1, fy, panel_w - 2, filter_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(22, 28, 46, a8)));
        R_DrawFill32(panel_x + 1, fy + filter_h - 1, panel_w - 2, 1,
                     MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(110, 150, 220, a8)));

        if (db_dropdown_filter_len == 0) {
            db_draw_text(panel_x + 4, fy + (filter_h - db_font_h) / 2,
                         panel_w - 8,
                         db_L_dropdown_filter(),
                         MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(130, 145, 180, 255)), font_pic);
        } else {
            db_draw_text(panel_x + 4, fy + (filter_h - db_font_h) / 2,
                         panel_w - 8, db_dropdown_filter,
                         MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(230, 240, 255, 255)), font_pic);
            int cursor_x = panel_x + 4 + db_dropdown_filter_len * db_font_w;
            if (cursor_x < panel_x + panel_w - 4) {
                int blink = (cls.realtime / 400u) & 1;
                if (blink)
                    R_DrawFill32(cursor_x,
                                 fy + (filter_h - db_font_h) / 2,
                                 db_max(1, db_font_w / 6), db_font_h,
                                 MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, a8)));
            }
        }
    }

    /* Entry rows — "(any)" first, then filtered suggestions. */
    int y0 = panel_y + 2 + filter_h;
    int row = 0;

    int ry = y0 + row * row_h;
    bool hover_any = db_point_in(hx, hy, panel_x, ry, panel_w, row_h);
    if (hover_any)
        R_DrawFill32(panel_x, ry, panel_w, row_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(50, 80, 120, a8)));
    db_draw_text(panel_x + 4, ry + (row_h - db_font_h) / 2, panel_w - 8,
                 db_L_dropdown_any(), MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(200, 210, 230, 255)), font_pic);
    row++;

    int max_rows_body = body_rows - 1;
    int total         = db_dropdown_filtered_count;
    int max_scroll    = db_max(0, total - max_rows_body);
    if (db_dropdown_scroll > max_scroll) db_dropdown_scroll = max_scroll;
    if (db_dropdown_scroll < 0)          db_dropdown_scroll = 0;

    db_dropdown_hover = -1;
    for (int vi = 0; vi < max_rows_body; vi++) {
        int fi = db_dropdown_scroll + vi;
        if (fi >= total) break;
        int si = db_dropdown_filtered[fi];
        ry = y0 + (row++) * row_h;
        bool hover = db_point_in(hx, hy, panel_x, ry, panel_w, row_h);
        if (hover) {
            R_DrawFill32(panel_x, ry, panel_w, row_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(50, 80, 120, a8)));
            db_dropdown_hover = si;
        }
        db_draw_text(panel_x + 4, ry + (row_h - db_font_h) / 2,
                     panel_w - 8, db_suggest_vals[si],
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 245, 255)), font_pic);
    }

    if (hover_any) db_dropdown_hover = -2;

    if (total == 0) {
        const char *msg = db_suggest_count == 0
            ? db_L_dropdown_no_values()
            : db_L_dropdown_no_match();
        db_draw_text(panel_x + 4, y0 + row * row_h + 2,
                     panel_w - 8, msg,
                     MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(150, 150, 150, 255)), font_pic);
    }
}

/* Server-browser-style triangular-dot grip. Mirrors sb_draw grip at
 * serverbrowser.c:2122 exactly so the two overlays feel identical. */
static void db_draw_grip(uint32_t a8)
{
    int gx = db_grip_x;
    int gy = db_grip_y;
    uint32_t gc = MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(60, 60, 80, a8));
    /* 3x3 pixel dots scaled to base metrics; the unscaled constants
     * (3 px, 8 px offsets) are what the server browser uses. On
     * higher db_grip values the grid grows proportionally. */
    int dot = db_max(2, db_grip / 4);
    int o1  = db_grip / 2 - dot / 2;
    int o2  = db_grip - dot;
    int o0  = 0;
    R_DrawFill32(gx + o2, gy + o2, dot, dot, gc);
    R_DrawFill32(gx + o1, gy + o2, dot, dot, gc);
    R_DrawFill32(gx + o2, gy + o1, dot, dot, gc);
    R_DrawFill32(gx + o0, gy + o2, dot, dot, gc);
    R_DrawFill32(gx + o2, gy + o0, dot, dot, gc);
    R_DrawFill32(gx + o1, gy + o1, dot, dot, gc);
}

static void db_format_demo_hint(char *text, size_t size, const di_entry_t *e)
{
    const bool ru = db_lang_is_ru();
    const char *unknown = ru ? "Нет данных" : "Not recorded";
    const char *maps = e->maps && *e->maps ? e->maps : e->map;
    char date[64];
    time_t stamp = (time_t)e->mtime;
    struct tm *lt = stamp > 0 ? localtime(&stamp) : NULL;
    if (!lt || !strftime(date, sizeof(date), ru ? "%d.%m.%Y %H:%M:%S" : "%Y-%m-%d %H:%M:%S", lt))
        Q_strlcpy(date, unknown, sizeof(date));
    const char *date_label = (e->flags & DI_FLAG_PACKED)
        ? (ru ? "Дата архива (местное время)" : "Archive date (local time)")
        : (ru ? "Дата файла (местное время)" : "File date (local time)");
    Q_snprintf(text, size, ru
        ? "%s\nКарта: %s\nИгроки: %s\nМод: %s\n%s: %s\x1fПуть: %s%s"
        : "%s\nMap: %s\nPlayers: %s\nMod: %s\n%s: %s\x1fPath: %s%s",
        e->display_filename, maps && *maps ? maps : unknown,
        e->players && *e->players ? e->players : unknown,
        e->mods && *e->mods ? e->mods : e->mod, date_label, date,
        e->display_path,
        e->path[1] == 'h' ? (ru ? "\nВ пользовательской папке игры" : "\nIn the user game directory") : "");
}

static void db_draw_demo_hint(int mx, int my, int width, int height)
{
    const di_entry_t *e = NULL;
    if (uis.mouseInside && db_dropdown_chip < 0 && !db_dragging && !db_resizing && !db_col_resizing &&
        !db_listpane_resizing && !db_sel_active &&
        db_point_in(mx, my, db_list_x, db_list_hdr_y + db_list_hdr_h,
                    db_list_w, db_list_h - db_list_hdr_h)) {
        int row = (my - db_list_hdr_y - db_list_hdr_h) / db_row_h;
        e = db_view_demo(db_scroll + row);
        if (e) {
            int shift = db_checkbox_w + 4 + db_font_w + 2;
            int x = db_columns[DB_SORT_FILENAME].x + shift;
            const char *name = e->display_filename;
            int w = min(db_columns[DB_SORT_FILENAME].w - shift,
                        db_glyph_count(name ? name : "") * db_advance_w);
            if (mx < x || mx >= x + w) e = NULL;
        }
    }
    char text[4096];
    text[0] = 0;
    if (e) db_format_demo_hint(text, sizeof(text), e);
    UI_DrawHoverHint(&db_hover_hint, (uintptr_t)e, text, width, height, mx, my, cls.realtime);
}

void DB_Draw(int hud_width, int hud_height, int font_pic)
{
    if (!db_visible)
        return;

    char selected_path[MAX_OSPATH] = "";
    if (db_projection_revision == DI_Revision())
        db_capture_selected_path(selected_path, sizeof(selected_path));
    DI_EnsureLoaded();
    bool changed = db_projection_revision != DI_Revision();
    const char *active = FS_ActiveGame();
    if (changed || Q_stricmp(db_seen_game, active)) {
        Q_strlcpy(db_seen_game, active, sizeof(db_seen_game));
        db_search_dirty = true;
        memset(&db_hover_hint, 0, sizeof(db_hover_hint));
    }
    if (db_search_dirty) {
        db_rebuild_filter();
        if (changed) db_restore_selected_path(selected_path);
    }

    db_compute_layout(hud_width, hud_height);
    int a8 = db_effective_alpha_u8();
    bool fs_on = db_fullscreen_on();

    R_ClearColor();
    R_SetAlpha(1.0f);

    int hx, hy;
    db_get_hud_mouse(&hx, &hy);

    /* Background + borders. */
    R_DrawFill32(db_win_x, db_win_y, db_win_w, db_win_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_PANEL, db_color(16, 20, 28, a8)));
    R_DrawFill32(db_win_x, db_win_y, db_win_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(80, 96, 120, a8)));
    R_DrawFill32(db_win_x, db_win_y + db_win_h - 1, db_win_w, 1,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(80, 96, 120, a8)));
    R_DrawFill32(db_win_x, db_win_y, 1, db_win_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(80, 96, 120, a8)));
    R_DrawFill32(db_win_x + db_win_w - 1, db_win_y, 1, db_win_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(80, 96, 120, a8)));

    /* Header bar. */
    R_DrawFill32(db_win_x + 1, db_win_y + 1, db_win_w - 2, db_header_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(28, 40, 60, a8)));
    db_draw_text(db_win_x + db_pad,
                 db_win_y + (db_header_h - db_font_h) / 2 + 1,
                 db_win_w - db_pad * 2, db_L_title(),
                 MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, 255)), font_pic);

    /* Fullscreen button [F]. */
    {
        bool hover = db_point_in(hx, hy, db_fs_x, db_fs_y, db_fs_w, db_fs_h);
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(60, 80, 60, a8))
                            : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(35, 50, 35, a8));
        if (fs_on) bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(80, 100, 60, a8))
                              : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(50, 70, 35, a8));
        R_DrawFill32(db_fs_x, db_fs_y, db_fs_w, db_fs_h, bg);
        uint32_t fg = fs_on ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, db_color(200, 255, 200, 255))
                            : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(180, 200, 180, 255));
        db_draw_text(db_fs_x + db_font_w,
                     db_fs_y + (db_fs_h - db_font_h) / 2 + 1,
                     db_font_w * 3, "F", fg, font_pic);
    }

    /* Gear / settings button. */
    {
        bool hover = db_point_in(hx, hy, db_cfg_x, db_cfg_y, db_cfg_w, db_cfg_h);
        R_DrawFill32(db_cfg_x, db_cfg_y, db_cfg_w, db_cfg_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(60, 70, 100, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(40, 45, 65, a8)));
        db_draw_gear_icon(db_cfg_x, db_cfg_y, db_cfg_w, db_cfg_h,
                          hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 255, 255, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(200, 220, 255, 255)));
    }

    /* Q2PRO-X Patch-2 "play selected (N)" pill. Enabled only
     * when the playlist module reports a non-empty selection.
     * Click builds a queue from the current filtered/sorted
     * visible order and starts playback at item 0. */
    {
        int sel_n = PL_SelectedCount();
        bool enabled = sel_n > 0;
        bool hover   = enabled &&
            db_point_in(hx, hy, db_playsel_x, db_playsel_y,
                        db_playsel_w, db_playsel_h);
        uint32_t bg = enabled
            ? (hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(70, 110, 70, a8))
                     : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(45, 80, 45, a8)))
            : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(30, 35, 35, a8));
        R_DrawFill32(db_playsel_x, db_playsel_y,
                     db_playsel_w, db_playsel_h, bg);

        char buf[64];
        if (enabled)
            Q_snprintf(buf, sizeof(buf), db_L_play_sel_fmt(), sel_n);
        else
            Q_strlcpy(buf, db_L_play_sel(), sizeof(buf));
        /* Q2PRO-X 2026-04-26: glyph-cell width — Cyrillic 1 cell = 2 bytes. */
        int tx = db_playsel_x +
                 (db_playsel_w - db_glyph_count(buf) * db_font_w) / 2;
        int ty = db_playsel_y + (db_playsel_h - db_font_h) / 2;
        uint32_t fg = enabled
            ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 255, 220, 255))
            : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(130, 140, 140, 255));
        db_draw_text(tx, ty, db_playsel_w, buf, fg, font_pic);
    }

    /* Q2PRO-X 2026-04-26 follow-up: "Clear selection" button — only
     * drawn / clickable when PL_SelectedCount() > 0. Neutral-tinted
     * to distinguish from the green play-selected pill. Action is
     * scoped to PL_ClearSelection() — does NOT touch search, chips,
     * tabs, focused row, detail-pane text selection, or playback
     * queue / current playback. */
    if (db_selclear_w > 0) {
        bool hover = db_point_in(hx, hy, db_selclear_x, db_selclear_y,
                                 db_selclear_w, db_selclear_h);
        uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(110, 80, 80, a8))
                            : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(70, 50, 50, a8));
        R_DrawFill32(db_selclear_x, db_selclear_y,
                     db_selclear_w, db_selclear_h, bg);
        const char *clr_label = db_L_clear_selection();
        int gx = db_selclear_x +
                 (db_selclear_w - db_glyph_count(clr_label) * db_font_w) / 2;
        int gy = db_selclear_y + (db_selclear_h - db_font_h) / 2;
        db_draw_text(gx, gy, db_selclear_w, clr_label,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 230, 230, 255))
                           : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 200, 200, 255)),
                     font_pic);
    }

    /* Close button [X]. */
    {
        bool hover = db_point_in(hx, hy, db_close_x, db_close_y, db_close_w, db_close_h);
        R_DrawFill32(db_close_x, db_close_y, db_close_w, db_close_h,
                     hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(180, 50, 50, a8))
                           : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(80, 30, 30, a8)));
        db_draw_text(db_close_x + db_font_w,
                     db_close_y + (db_close_h - db_font_h) / 2 + 1,
                     db_font_w * 3, "X",
                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(240, 240, 240, 255)), font_pic);
    }

    /* Search bar — focused / unfocused state visible. */
    {
        uint32_t bg = db_search_focused
            ? MenuColors_Get(MENU_COLOR_WINDOW_FIELD, db_color(22, 28, 46, a8))
            : MenuColors_Get(MENU_COLOR_WINDOW_FIELD, db_color(10, 14, 22, a8));
        R_DrawFill32(db_search_x, db_search_y, db_search_w, db_search_h, bg);
        /* Bottom underline — brighter and solid while focused. */
        R_DrawFill32(db_search_x, db_search_y + db_search_h - 1, db_search_w, 1,
                     db_search_focused
                        ? MenuColors_Get(MENU_COLOR_WINDOW_BORDER, db_color(110, 150, 220, a8))
                        : MenuColors_Get(MENU_COLOR_WINDOW_FIELD, db_color(60, 80, 110, a8)));

        if (db_search_len == 0 && !db_search_focused) {
            db_draw_text(db_search_x + 4,
                         db_search_y + (db_search_h - db_font_h) / 2,
                         db_search_w - 8,
                         db_L_search_placeholder(),
                         MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(120, 130, 160, 255)), font_pic);
        } else {
            db_draw_text(db_search_x + 4,
                         db_search_y + (db_search_h - db_font_h) / 2,
                         db_search_w - 8 - (db_search_len ? db_search_clr_w : 0),
                         db_search_buf,
                         MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(230, 240, 255, 255)), font_pic);
            /* Caret — only while focused. Mirrors sb blink cadence.
             * Positioned at `db_search_cursor` so LEFT/RIGHT/HOME/END
             * moves the visible caret mid-string. */
            if (db_search_focused) {
                int cur = db_search_cursor;
                if (cur < 0)               cur = 0;
                if (cur > db_search_len)   cur = db_search_len;
                int cursor_x = db_search_x + 4 + cur * db_font_w;
                if (cursor_x < db_search_x + db_search_w - 4) {
                    int blink = (cls.realtime / 400u) & 1;
                    if (blink)
                        R_DrawFill32(cursor_x,
                                     db_search_y + (db_search_h - db_font_h) / 2,
                                     db_max(1, db_font_w / 6), db_font_h,
                                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, a8)));
                }
            }
        }
        /* Clear button [x] when there is text. */
        if (db_search_len > 0) {
            bool chover = db_point_in(hx, hy, db_search_clr_x,
                                      db_search_y, db_search_clr_w,
                                      db_search_h);
            db_draw_text(db_search_clr_x + db_font_w,
                         db_search_y + (db_search_h - db_font_h) / 2,
                         db_font_w * 3,
                         "x",
                         chover ? MenuColors_Get(MENU_COLOR_WINDOW_ERROR, db_color(250, 140, 140, 255))
                                : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(160, 120, 120, 255)),
                         font_pic);
        }
    }

    /* Tab bar.  Active tab highlighted with a brighter fill and an
     * accent underline; inactive tabs get a flat dark fill.  Hover
     * picks up a slight tint so the click target is obvious. */
    {
        bool compact = db_tabs_compact;
        for (int t = 0; t < DB_VIEW_COUNT; t++) {
            const char *label = compact ? db_L_tab_short(t) : db_L_tab_full(t);
            int tx = db_tab_x[t];
            int tw = db_tab_w[t];
            int ty = db_tab_row_y[t];
            int th = db_tab_item_h;
            bool active = (t == db_view_kind);
            bool hover  = db_point_in(hx, hy, tx, ty, tw, th);

            /* Body — active = brighter, hover = mid, inactive = dark. */
            uint32_t bg = active ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, db_color(64, 88, 130, a8))
                          : hover ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, db_color(50, 64, 90, a8))
                                  : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(30, 38, 55, a8));
            R_DrawFill32(tx, ty, tw, th, bg);
            /* Accent underline on the active tab. */
            if (active) {
                R_DrawFill32(tx, ty + th - 2, tw, 2,
                             MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(120, 170, 230, 255)));
            }
            /* Label — glyph-cell width so RU labels center correctly. */
            uint32_t fg = active ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 255, 255, 255))
                                 : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(200, 215, 240, 255));
            int label_w = db_glyph_count(label) * db_font_w;
            db_draw_text(tx + (tw - label_w) / 2,
                         ty + (th - db_font_h) / 2,
                         tw, label, fg, font_pic);
        }
    }

    /* Chip row. */
    for (int i = 0; i < DB_CHIP_COUNT; i++)
        db_draw_chip(i, hx, hy, a8, font_pic);

    /* Compact controls: green autoscan, blue manual action, shared font/alpha. */
    for (int button = 0; button < 2; button++) {
        int x = button ? db_index_refresh_x : db_index_auto_x;
        int width = button ? db_index_refresh_w : db_index_auto_w;
        bool busy = button && DI_IsRebuilding();
        bool enabled = !button && db_index_autoscan->integer;
        bool hover = !busy && db_point_in(hx, hy, x, db_index_y, width, db_index_h);
        uint32_t border, bg, fg;
        if (button) {
            border = busy ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(65, 81, 103, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(82, 131, 185, a8));
            bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(48, 82, 124, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(32, 55, 85, a8));
            fg = busy ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(148, 165, 186, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(211, 232, 255, 255));
        } else {
            border = enabled ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, db_color(93, 156, 127, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(68, 106, 92, a8));
            bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(43, 82, 66, a8)) : enabled ? MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(31, 63, 51, a8)) : MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(26, 44, 39, a8));
            fg = enabled ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, db_color(207, 244, 222, 255)) : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(182, 212, 197, 255));
        }
        // Clipped corners and an inset face separate each button from the row.
        R_DrawFill32(x + 1, db_index_y, width - 2, db_index_h, border);
        R_DrawFill32(x, db_index_y + 1, width, db_index_h - 2, border);
        R_DrawFill32(x + 1, db_index_y + 1, width - 2, db_index_h - 2, bg);
        int tx = x + db_pad;
        int ty = db_index_y + (db_index_h - db_font_h) / 2;
        if (!button) {
            int box = max(9, db_font_h + 2);
            int by = db_index_y + (db_index_h - box) / 2;
            R_DrawFill32(tx, by, box, box, border);
            R_DrawFill32(tx + 1, by + 1, box - 2, box - 2, MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(16, 31, 25, a8)));
            if (enabled)
                R_DrawCheckMark(tx, by, box, fg);
            tx += box + db_pad;
        }
        const char *label = db_L_index(button, busy);
        if (button) {
            int text_w = db_glyph_count(label) * db_advance_w + db_font_w - db_advance_w;
            tx = max(tx, x + (width - text_w) / 2);
        }
        db_draw_text(tx, ty, x + width - db_pad - tx, label, fg, font_pic);
    }

    /* List column header with sort arrows. */
    R_DrawFill32(db_list_x, db_list_hdr_y, db_list_w, db_list_hdr_h,
                 MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(22, 30, 44, a8)));
    for (int i = 0; i < DB_SORT_COUNT; i++) {
        bool active = (db_sort_col == db_columns[i].sort_key);
        uint32_t fg = active
            ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(255, 230, 170, 255))
            : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(200, 210, 230, 255));
        bool hover = db_point_in(hx, hy,
                                 db_columns[i].x,
                                 db_list_hdr_y,
                                 db_columns[i].w,
                                 db_list_hdr_h);
        if (hover) {
            R_DrawFill32(db_columns[i].x,
                         db_list_hdr_y,
                         db_columns[i].w,
                         db_list_hdr_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(34, 45, 66, a8)));
        }
        char label[32];
        if (active) {
            /* Plain ASCII ^ / v to match the server browser's
             * sort-indicator glyphs exactly — conchars 0x1e/0x1f
             * render as blank rectangles on the browser's stock
             * font atlas. */
            Q_snprintf(label, sizeof(label), "%s %s",
                       db_columns[i].label,
                       db_sort_dir > 0 ? "^" : "v");
        } else {
            Q_strlcpy(label, db_columns[i].label, sizeof(label));
        }
        db_draw_text(db_columns[i].x + 2,
                     db_list_hdr_y + (db_list_hdr_h - db_font_h) / 2,
                     db_columns[i].w - 2, label, fg, font_pic);
    }

    /* Clamp scroll. */
    int rows_area_y = db_list_hdr_y + db_list_hdr_h;
    int rows_area_h = db_list_h - db_list_hdr_h;
    int max_rows    = rows_area_h / db_row_h;
    if (max_rows < 1) max_rows = 1;
    int max_scroll  = db_max(0, db_view_row_count - max_rows);
    if (db_scroll > max_scroll) db_scroll = max_scroll;
    if (db_scroll < 0)          db_scroll = 0;

    bool row_colors = cl_demo_browser_row_colors &&
                      cl_demo_browser_row_colors->integer != 0;

    for (int row = 0; row < max_rows; row++) {
        int idx = db_scroll + row;
        if (idx >= db_view_row_count) break;
        int ry_top = rows_area_y + row * db_row_h;
        db_view_row_t *vr = &db_view_rows[idx];
        if (vr->type == DB_ROW_GROUP) {
            /* Group row — flat dark band with [+]/[-] expand marker
             * + label + child count. Indent by 12 px per level. */
            uint32_t bg = (idx == db_selected)
                ? MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, db_color(60, 90, 140, a8))
                : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(38, 50, 72, a8));
            R_DrawFill32(db_list_x, ry_top, db_list_w, db_row_h, bg);

            int indent = vr->level * 12;
            const char *marker = vr->expanded ? "[-]" : "[+]";
            uint32_t fg = (idx == db_selected)
                ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 255, 255, 255))
                : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, 255));
            db_draw_text(db_list_x + 4 + indent, ry_top + 2,
                         db_list_w - 4 - indent,
                         marker, fg, font_pic);
            db_draw_text(db_list_x + 4 + indent + 4 * db_font_w,
                         ry_top + 2,
                         db_list_w - 4 - indent - 4 * db_font_w,
                         vr->label, fg, font_pic);
            continue;
        }
        const di_entry_t *e = DI_GetEntry(vr->entry_index);
        if (!e) continue;

        int ry = rows_area_y + row * db_row_h;
        if (idx == db_selected) {
            R_DrawFill32(db_list_x, ry, db_list_w, db_row_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_SELECTION, db_color(60, 90, 140, a8)));
        } else if (row_colors && (idx & 1)) {
            /* Higher-contrast alt row bg — the prior a8/2 tint was
             * nearly invisible on the default dark overlay. Now a
             * solid lighter slate-blue that stays visible even when
             * alpha is cranked down. */
            R_DrawFill32(db_list_x, ry, db_list_w, db_row_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(40, 52, 72, a8)));
        }

        uint32_t fg       = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(230, 240, 255, 255));
        uint32_t broken_c = MenuColors_Get(MENU_COLOR_WINDOW_ERROR, db_color(240, 160, 140, 255));
        uint32_t partial_c = MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(235, 205, 140, 255)); /* amber — playable but incomplete */
        bool     broken   = (e->flags & DI_FLAG_BROKEN) != 0;
        bool     partial  = !broken && (e->flags & DI_FLAG_PARTIAL) != 0;

        char size_buf[24];
        char date_buf[24];
        db_format_size(size_buf, sizeof(size_buf), e->size);
        db_format_mtime(date_buf, sizeof(date_buf), e->mtime);

        /* Per-cell colour: filename + size + date stay on the neutral
         * foreground; map / pov / mod get hash-tinted shades; type
         * gets a fixed colour per demo kind. Selection, broken, and
         * partial-metadata state override the per-cell colour.
         * Partial is amber (still playable, just incomplete); broken
         * is red-ish (genuinely unplayable). */
        uint32_t tint_override = broken ? broken_c : (partial ? partial_c : 0);
        uint32_t c_name = tint_override ? tint_override : fg;
        uint32_t c_type = tint_override ? tint_override : db_color_for_type(e->type);
        uint32_t c_map  = tint_override ? tint_override
                                        : (e->map && e->map[0]
                                               ? db_tint(e->map, 130, 170, 240)
                                               : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(140, 150, 180, 255)));
        uint32_t c_pov  = tint_override ? tint_override
                                        : (e->pov && e->pov[0]
                                               ? db_tint(e->pov, 240, 180, 110)
                                               : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(140, 150, 180, 255)));
        uint32_t c_size = tint_override ? tint_override : fg;
        uint32_t c_date = tint_override ? tint_override : fg;

        /* Browser columns render the sanitised `display_filename` so
         * bytes outside the Quake conchars range don't come out as
         * mojibake. The raw `filename` is never touched — playback
         * still uses `e->path`. */
        const char *mod_str = (e->mod && e->mod[0]) ? e->mod : "baseq2";
        uint32_t c_mod = tint_override ? tint_override
                                       : db_tint(mod_str, 170, 210, 150);
        const char *vals[DB_SORT_COUNT] = {
            (e->display_filename && e->display_filename[0])
                ? e->display_filename
                : (e->filename ? e->filename : "?"),
            e->map ? e->map : "",
            e->pov ? e->pov : "",
            mod_str,
            DI_TypeLabel(e->type),
            size_buf,
            date_buf,
        };
        uint32_t vcols[DB_SORT_COUNT] = {
            c_name, c_map, c_pov, c_mod, c_type, c_size, c_date,
        };

        /* Selection overrides per-cell tinting so the highlighted row
         * stays readable against the selection background. */
        if (idx == db_selected) {
            for (int i = 0; i < DB_SORT_COUNT; i++)
                vcols[i] = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 255, 255, 255));
        }

        for (int i = 0; i < DB_SORT_COUNT; i++) {
            if (i == DB_SORT_FILENAME) {
                /* Q2PRO-X Patch-2: reserve a small checkbox gutter
                 * at the left edge of the filename column. Draws a
                 * simple 2-px-wall hollow square, filled when the
                 * entry is currently selected in the playlist
                 * module. Shifted text starts after the gutter. */
                int cb_pad_v = (db_row_h - (db_font_h + 2)) / 2;
                int cb_x = db_columns[i].x;
                int cb_y = ry + cb_pad_v;
                int cb_s = db_font_h + 2;
                uint32_t box_fg = (idx == db_selected)
                    ? MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(255, 255, 255, 255))
                    : MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(180, 200, 230, 255));
                /* Outline. */
                R_DrawFill32(cb_x,               cb_y,             cb_s, 1, box_fg);
                R_DrawFill32(cb_x,               cb_y + cb_s - 1,  cb_s, 1, box_fg);
                R_DrawFill32(cb_x,               cb_y,             1, cb_s, box_fg);
                R_DrawFill32(cb_x + cb_s - 1,    cb_y,             1, cb_s, box_fg);
                if (e->path && PL_IsSelected(e->path)) {
                    uint32_t tick_fg = (idx == db_selected)
                        ? MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, db_color(170, 255, 170, 255))
                        : MenuColors_Get(MENU_COLOR_WINDOW_SUCCESS, db_color(120, 220, 120, 255));
                    R_DrawFill32(cb_x + 2, cb_y + 2,
                                 cb_s - 4, cb_s - 4, tick_fg);
                }
                /* Favorite marker — `*` after the checkbox, bright
                 * yellow when favorited, dim grey when not. Click
                 * hit-test in DB_KeyEvent uses the same x/w. */
                int star_x = cb_x + cb_s + 2;
                int star_w = db_font_w;
                bool is_fav = e->path && DBS_IsFavorite(e->path);
                uint32_t star_fg = is_fav
                    ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(255, 220, 80, 255))
                    : ((idx == db_selected)
                        ? MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(120, 130, 150, 255))
                        : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(80, 90, 110, 255)));
                db_draw_text(star_x, ry + 2, star_w, "*",
                             star_fg, font_pic);
                int shift = db_checkbox_w + 4 + star_w + 2;
                db_draw_text(db_columns[i].x + shift, ry + 2,
                             db_columns[i].w - shift,
                             vals[i], vcols[i], font_pic);
            } else {
                db_draw_text(db_columns[i].x, ry + 2, db_columns[i].w,
                             vals[i], vcols[i], font_pic);
            }
        }
    }

    /* Column splitter lines — drawn on top of rows so the user can
     * always see where to grab. 2 px wide vertical bars between
     * every pair of adjacent columns, extending through the full
     * list height. The hit zone for the drag handler is slightly
     * wider than the visible line to stay forgiving. */
    {
        uint32_t split_solid = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(90, 110, 150, a8));
        uint32_t split_hot   = MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(150, 180, 230, a8));
        int top    = db_list_hdr_y;
        int height = db_list_h;
        for (int i = 0; i < DB_SORT_COUNT - 1; i++) {
            int sx = db_columns[i].x + db_columns[i].w;
            bool hover = (hx >= sx - db_max(3, db_font_w / 2) &&
                          hx <= sx + db_max(3, db_font_w / 2) &&
                          hy >= db_list_hdr_y &&
                          hy < db_list_y + db_list_h);
            uint32_t col = (db_col_resizing && db_col_resize_idx == i)
                ? split_hot
                : (hover ? split_hot : split_solid);
            R_DrawFill32(sx, top, 2, height, col);
        }
    }

    /* Visible row scrollbar.  Match server browser style: solid dark
     * track, blue-gray thumb with hover variant, 1-px inset.  Hidden
     * entirely when the list fits without scrolling — the lane stays
     * reserved in layout so list_w doesn't twitch when filters change
     * the row count. */
    {
        int rows_total   = db_view_row_count;
        int rows_visible = (db_list_h - db_list_hdr_h) / db_row_h;
        if (rows_visible < 1) rows_visible = 1;

        if (rows_total > rows_visible) {
            int track_x = db_scrollbar_x;
            int track_y = db_scrollbar_y;
            int track_w = db_scrollbar_w;
            int track_h = db_scrollbar_h;

            R_DrawFill32(track_x, track_y, track_w, track_h,
                         MenuColors_Get(MENU_COLOR_WINDOW_PANEL, db_color(20, 20, 30, a8)));

            int thumb_h = (track_h * rows_visible) / rows_total;
            if (thumb_h < 8) thumb_h = 8;
            int range = track_h - thumb_h;
            int scroll_range = rows_total - rows_visible;
            int thumb_y = track_y + (scroll_range > 0
                                     ? (range * db_scroll) / scroll_range
                                     : 0);
            if (thumb_y < track_y) thumb_y = track_y;
            if (thumb_y + thumb_h > track_y + track_h)
                thumb_y = track_y + track_h - thumb_h;

            db_scrollbar_thumb_y = thumb_y;
            db_scrollbar_thumb_h = thumb_h;

            bool thumb_hover = db_point_in(hx, hy, track_x, thumb_y,
                                           track_w, thumb_h)
                               || db_scrollbar_dragging;
            R_DrawFill32(track_x + 1, thumb_y, track_w - 2, thumb_h,
                         thumb_hover ? MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, db_color(80, 80, 120, a8))
                                     : MenuColors_Get(MENU_COLOR_WINDOW_SCROLLBAR, db_color(50, 50, 80, a8)));
        } else {
            /* Disable hit-testing when scrollbar is hidden. */
            db_scrollbar_thumb_y = 0;
            db_scrollbar_thumb_h = 0;
        }
    }

    /* List / detail splitter line (only when the detail pane is on). */
    if (cl_demo_browser_show_details &&
        cl_demo_browser_show_details->integer != 0 &&
        db_detail_w > 0) {
        int sx = db_list_x + db_list_w;
        int split_hit = db_max(3, db_pad / 2 + 2);
        bool hover = (hx >= sx - split_hit && hx <= sx + split_hit &&
                      hy >= db_list_y && hy < db_list_y + db_list_h);
        uint32_t col = (db_listpane_resizing || hover)
            ? MenuColors_Get(MENU_COLOR_WINDOW_ACCENT, db_color(170, 200, 240, a8))
            : MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(110, 130, 170, a8));
        R_DrawFill32(sx, db_list_y, 2, db_list_h, col);
    }

    /* Detail pane. Uses db_draw_wrapped so long paths / players /
     * map names wrap across multiple lines instead of being
     * ellipsis-truncated — user asked for honest wrapping, there is
     * plenty of vertical room. */
    if (cl_demo_browser_show_details && cl_demo_browser_show_details->integer) {
        R_DrawFill32(db_detail_x, db_detail_y, db_detail_w, db_detail_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_PANEL, db_color(12, 14, 20, a8)));

        /* Fragment capture is ONLY active inside the detail-pane
         * draw block — list rows and status text must not be
         * selectable. Fragments are rebuilt every draw so
         * scrolling / layout changes don't produce stale indices. */
        db_frag_count   = 0;
        db_frag_capture = true;

        const di_entry_t *e_sel = db_view_demo(db_selected);
        const db_view_row_t *grp_sel = NULL;
        if (!e_sel && db_selected >= 0 && db_selected < db_view_row_count &&
            db_view_rows[db_selected].type == DB_ROW_GROUP) {
            grp_sel = &db_view_rows[db_selected];
        }

        /* Favorite-action button in the detail pane top-right.  Same
         * label-switching pattern as the server browser, with a
         * multi-select extension: when the playlist has checkbox
         * selections the button operates on the WHOLE checked set
         * (Add (N) / Remove (N)) instead of just the focused row.
         *
         * Mode resolution for multi-select:
         *   any-not-favorite ⇒ "Add to Fav (N)"
         *   all-already-favorite ⇒ "Remove Fav (N)"
         *
         * Single-select (no checkboxes) keeps the original
         * single-row toggle behaviour. */
        db_fav_btn_w = 0;
        bool multi_active = PL_SelectedCount() > 0;
        char fav_label_buf[64] = "";
        const char *fav_label = NULL;
        bool fav_action_add = false;   /* true → Add, false → Remove */

        if (multi_active) {
            /* Walk visible demo leaves to count selected favorites
             * vs. selected non-favorites. The action that LANDS is
             * "Add" if any selected non-favorites exist, otherwise
             * "Remove" — i.e. the button preferentially expands
             * favorites when the user has a mix. */
            int n_sel = 0, n_sel_not_fav = 0;
            for (int i = 0; i < db_view_row_count; i++) {
                const di_entry_t *ee = db_view_demo(i);
                if (!ee || !ee->path) continue;
                if (!PL_IsSelected(ee->path)) continue;
                n_sel++;
                if (!DBS_IsFavorite(ee->path)) n_sel_not_fav++;
            }
            fav_action_add = (n_sel_not_fav > 0);
            /* Q2PRO-X 2026-04-26: localized multi-select label.  Uses
             * the per-locale `(%d)` format string so RU "Убрать (%d)"
             * stays compact. */
            Q_snprintf(fav_label_buf, sizeof(fav_label_buf),
                       fav_action_add ? db_L_add_to_fav_fmt()
                                      : db_L_remove_fav_fmt(),
                       n_sel);
            fav_label = fav_label_buf;
        } else if (e_sel && e_sel->path) {
            bool is_fav = DBS_IsFavorite(e_sel->path);
            fav_action_add = !is_fav && db_view_kind != DB_VIEW_FAVORITES;
            fav_label = fav_action_add ? db_L_add_to_fav() : db_L_remove_fav();
        }
        if (fav_label) {
            /* Glyph-cell width — RU labels (Cyrillic UTF-8) measure
             * correctly via db_glyph_count(). */
            int btn_w = db_glyph_count(fav_label) * db_font_w + 2 * db_pad;
            int btn_h = db_font_h + db_pad;
            int btn_x = db_detail_x + db_detail_w - btn_w - db_pad;
            int btn_y = db_detail_y + db_pad;
            if (btn_x > db_detail_x + db_pad) {
                db_fav_btn_x = btn_x;
                db_fav_btn_y = btn_y;
                db_fav_btn_w = btn_w;
                db_fav_btn_h = btn_h;
                bool hover = db_point_in(hx, hy, btn_x, btn_y, btn_w, btn_h);
                /* Yellow tint for "Remove" (the button currently
                 * undoes a favorite); blue tint for "Add". Mirrors
                 * the per-row star marker colours. */
                bool tint_yellow = !fav_action_add;
                uint32_t bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(80, 100, 140, a8))
                                    : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(40, 56, 84, a8));
                if (tint_yellow) {
                    bg = hover ? MenuColors_Get(MENU_COLOR_WINDOW_HOVER, db_color(160, 130, 50, a8))
                               : MenuColors_Get(MENU_COLOR_WINDOW_BUTTON, db_color(120, 95, 35, a8));
                }
                R_DrawFill32(btn_x, btn_y, btn_w, btn_h, bg);
                /* 1-px outline. */
                uint32_t outline = MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(120, 140, 180, a8));
                R_DrawFill32(btn_x, btn_y, btn_w, 1, outline);
                R_DrawFill32(btn_x, btn_y + btn_h - 1, btn_w, 1, outline);
                R_DrawFill32(btn_x, btn_y, 1, btn_h, outline);
                R_DrawFill32(btn_x + btn_w - 1, btn_y, 1, btn_h, outline);
                int label_w = db_glyph_count(fav_label) * db_font_w;
                uint32_t fg = tint_yellow ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(255, 230, 150, 255))
                                          : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, 255));
                db_draw_text(btn_x + (btn_w - label_w) / 2,
                             btn_y + (btn_h - db_font_h) / 2,
                             btn_w, fav_label, fg, font_pic);
            }
        }

        if (grp_sel) {
            /* Group row summary — label + filtered demo count + a
             * compact expand/collapse hint.  Replaces the
             * "(no demo selected)" text and never shows stale
             * metadata from a previously-selected demo. */
            int dy = db_detail_y + db_pad - db_detail_scroll;
            int dx = db_detail_x + db_pad;
            int dw = db_detail_w - 2 * db_pad;
            uint32_t fg  = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, 255));
            uint32_t dim = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(180, 190, 210, 255));
            char line[256];

            Q_snprintf(line, sizeof(line), "%s", grp_sel->label);
            dy = db_draw_wrapped(dx, dy, dw, line, fg, font_pic);
            dy += db_row_h / 2;

            /* Q2PRO-X 2026-04-26: localized group summary.  Uses a
             * neutral RU plural ("%d демо в этой группе") so we don't
             * have to deal with case-by-count. */
            if (db_lang_is_ru())
                Q_snprintf(line, sizeof(line),
                           "%d демо в этой группе", grp_sel->child_count);
            else
                Q_snprintf(line, sizeof(line),
                           "%d demo%s under this group",
                           grp_sel->child_count,
                           grp_sel->child_count == 1 ? "" : "s");
            dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
            dy += db_row_h / 2;

            const char *hint = grp_sel->expanded
                ? db_L_collapse_hint() : db_L_expand_hint();
            db_draw_wrapped(dx, dy, dw, hint, dim, font_pic);
        } else if (e_sel) {
            const di_entry_t *e = e_sel;
            {
                int dy = db_detail_y + db_pad - db_detail_scroll;
                int dx = db_detail_x + db_pad;
                int dw = db_detail_w - 2 * db_pad;
                uint32_t fg   = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(220, 230, 255, 255));
                uint32_t dim  = MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(180, 190, 210, 255));
                char line[512];

                const char *disp_name = (e->display_filename && e->display_filename[0])
                    ? e->display_filename
                    : (e->filename ? e->filename : "?");
                const char *disp_path = (e->display_path && e->display_path[0])
                    ? e->display_path
                    : (e->path ? e->path : "");

                dy = db_draw_wrapped(dx, dy, dw, disp_name, fg, font_pic);

                /* Q2PRO-X 2026-04-26: localized field labels.  Values
                 * (path/type/size/date/map/pov/mod/players) stay raw —
                 * map/mod/player names are server data and `disp_path`
                 * is the byte-exact filesystem path. */
                Q_snprintf(line, sizeof(line), "%s %s",
                           db_L_field_path(), disp_path);
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                Q_snprintf(line, sizeof(line), "%s %s",
                           db_L_field_type(), DI_TypeLabel(e->type));
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                char sz[32], dt[32];
                db_format_size(sz, sizeof(sz), e->size);
                db_format_mtime(dt, sizeof(dt), e->mtime);
                Q_snprintf(line, sizeof(line), "%s %s", db_L_field_size(), sz);
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                Q_snprintf(line, sizeof(line), "%s %s", db_L_field_date(), dt);
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                Q_snprintf(line, sizeof(line), "%s %s", db_L_field_map(),
                           e->map && e->map[0] ? e->map : db_L_unknown());
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                /* Q2PRO-X 2026-04-28 v2: aggregate fields shown only
                 * when they carry strictly more than the primary
                 * single-value field, to keep the detail pane compact
                 * for ordinary single-segment demos. */
                if (e->maps && e->maps[0]
                    && e->map && Q_stricmp(e->maps, e->map) != 0) {
                    Q_snprintf(line, sizeof(line), "%s %s",
                               db_L_field_maps(), e->maps);
                    dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                }

                Q_snprintf(line, sizeof(line), "%s %s", db_L_field_pov(),
                           e->pov && e->pov[0] ? e->pov : db_L_none());
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                if (e->pov_keys && e->pov_keys[0]
                    && e->pov && Q_stricmp(e->pov_keys, e->pov) != 0) {
                    Q_snprintf(line, sizeof(line), "%s %s",
                               db_L_field_pov_keys(), e->pov_keys);
                    dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                }

                Q_snprintf(line, sizeof(line), "%s %s", db_L_field_mod(),
                           e->mod && e->mod[0] ? e->mod : "baseq2");
                dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);

                if (e->mods && e->mods[0]) {
                    const char *primary = (e->mod && e->mod[0]) ? e->mod : "baseq2";
                    if (Q_stricmp(e->mods, primary) != 0) {
                        Q_snprintf(line, sizeof(line), "%s %s",
                                   db_L_field_mods(), e->mods);
                        dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                    }
                }

                if (e->segment_count > 1) {
                    Q_snprintf(line, sizeof(line), "%s %d",
                               db_L_field_segments(), e->segment_count);
                    dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                }

                if (e->players && e->players[0]) {
                    Q_snprintf(line, sizeof(line), "%s %s",
                               db_L_field_players(), e->players);
                    dy = db_draw_wrapped(dx, dy, dw, line, dim, font_pic);
                }

                if (e->flags & DI_FLAG_BROKEN) {
                    dy = db_draw_wrapped(dx, dy, dw,
                                         db_L_warn_unreadable(),
                                         MenuColors_Get(MENU_COLOR_WINDOW_ERROR, db_color(240, 160, 140, 255)),
                                         font_pic);
                } else if (e->flags & DI_FLAG_PARTIAL) {
                    dy = db_draw_wrapped(dx, dy, dw,
                                         db_L_warn_partial(),
                                         MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(235, 205, 140, 255)),
                                         font_pic);
                }

                if (e->flags & DI_FLAG_PACKED) {
                    dy = db_draw_wrapped(dx, dy, dw,
                                         db_L_warn_packed(),
                                         MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(190, 210, 235, 255)),
                                         font_pic);
                }

                dy += db_row_h / 2;
                dy = db_draw_wrapped(dx, dy, dw,
                                     db_L_hotkeys(),
                                     MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(180, 190, 220, 255)),
                                     font_pic);
            }
        } else {
            db_draw_wrapped(db_detail_x + db_pad,
                            db_detail_y + db_pad,
                            db_detail_w - 2 * db_pad,
                            db_L_no_demo(),
                            MenuColors_Get(MENU_COLOR_WINDOW_MUTED, db_color(150, 150, 150, 255)), font_pic);
        }

        db_frag_capture = false;
        /* Drop any stale selection whose indices now point outside
         * the fresh fragment set (e.g. after changing which demo
         * is selected while a highlight was active). Rebuild
         * indexes are fully fresh each frame, so this is a cheap
         * bounds-check. */
        if (db_sel_has || db_sel_active) {
            int max_frag = db_frag_count - 1;
            if (db_sel_anc_frag > max_frag || db_sel_foc_frag > max_frag)
                db_clear_selection();
        }
        db_draw_selection_highlights(a8);
    }

    /* Status bar. Either shows the transient message (errors from
     * pre-flight checks — highlighted amber) or the normal row-
     * count line. Message auto-expires after DB_STATUS_MSG_MS. */
    {
        bool has_msg = db_status_msg[0] &&
                       (int)(db_status_msg_until_ms - cls.realtime) > 0;
        char line[256];
        if (has_msg) {
            Q_strlcpy(line, db_status_msg, sizeof(line));
        } else {
            /* Q2PRO-X 2026-04-26: status bar — RU/EN plural + the
             * "[rebuilding...]" suffix.  RU plural avoided via the
             * neutral "%d демо" form. */
            const char *rebuild = DI_IsRebuilding() ? db_L_rebuilding_suffix() : "";
            if (db_lang_is_ru())
                Q_snprintf(line, sizeof(line),
                           " %d из %d демо  [scale %.1fx  alpha %.2f]%s",
                           db_view_demo_count(),
                           DI_EntryCount(),
                           db_get_scale(),
                           cl_demo_browser_alpha ? cl_demo_browser_alpha->value : 0.85f,
                           rebuild);
            else
                Q_snprintf(line, sizeof(line),
                           " %d of %d demo%s  [scale %.1fx  alpha %.2f]%s",
                           db_view_demo_count(),
                           DI_EntryCount(),
                           DI_EntryCount() == 1 ? "" : "s",
                           db_get_scale(),
                           cl_demo_browser_alpha ? cl_demo_browser_alpha->value : 0.85f,
                           rebuild);
        }
        R_DrawFill32(db_win_x + 1, db_status_y, db_win_w - 2, db_row_h,
                     MenuColors_Get(MENU_COLOR_WINDOW_HEADER, db_color(24, 28, 36, a8)));
        uint32_t c = has_msg
            ? MenuColors_Get(MENU_COLOR_WINDOW_WARNING, db_color(240, 200, 120, 255))    /* amber — attention */
            : MenuColors_Get(MENU_COLOR_WINDOW_TEXT, db_color(200, 210, 230, 255));
        db_draw_text(db_win_x + db_pad, db_status_y + 2,
                     db_win_w - db_pad * 2, line, c, font_pic);
    }

    /* Resize grip — hidden in fullscreen mode so the window corner
     * stays clean; the drag path also rejects resize in that mode. */
    if (!fs_on)
        db_draw_grip(a8);

    /* Suggestion dropdown always draws last so it floats above the
     * list and detail pane. */
    db_draw_dropdown(hx, hy, a8, font_pic);
    db_draw_demo_hint(hx, hy, hud_width, hud_height);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

bool DB_IsActive(void)
{
    return db_visible;
}

static void db_open(void)
{
    /* Byte-for-byte mirror of SB_Show() — the server browser opens
     * this way and search input works for it from every invocation
     * path (console, keybind, menu action). Anything more exotic
     * (UI_ForceMenuOff on top, custom re-ordering) keeps
     * breaking the text-input pipeline in subtle ways. */
    if (cls.key_dest & KEY_CONSOLE) {
        if (cls.state < ca_active && !(cls.key_dest & KEY_MENU)) {
            UI_OpenMenu(UIMENU_MAIN);
        } else {
            Con_Close(true);
        }
    }

    db_visible = true;
    db_search_focused = false;
    db_dropdown_chip = -1;
    db_search_dirty = true;
    memset(&db_hover_hint, 0, sizeof(db_hover_hint));
    DI_BrowserOpened();
    Q_strlcpy(db_seen_game, FS_ActiveGame(), sizeof(db_seen_game));

    /* Q2PRO-X: restore last opened tab when remember_tab is on (default).
     * Direct assignment to db_view_kind here, not db_set_view() — at
     * this point db_view_row_count is 0 and db_set_view's path-restore
     * logic would no-op anyway. The first db_rebuild_filter() below
     * builds the view for whichever kind we land on.
     *
     * Storage form is the stable string name; legacy integer cvars
     * are accepted via db_view_from_name_or_legacy_int. */
    if (cl_demo_browser_remember_tab && cl_demo_browser_remember_tab->integer) {
        const char *raw = cl_demo_browser_last_tab ?
                          cl_demo_browser_last_tab->string : "all";
        db_view_kind_t k;
        if (db_view_from_name_or_legacy_int(raw, &k))
            db_view_kind = k;
        else
            db_view_kind = DB_VIEW_ALL;
    } else {
        db_view_kind = DB_VIEW_ALL;
    }

    db_rebuild_filter();

    IN_Activate();
}

static void db_close(void)
{
    if (!db_visible) return;
    if (db_dragging || db_resizing)
        db_save_geometry();
    db_visible           = false;
    memset(&db_hover_hint, 0, sizeof(db_hover_hint));
    db_dragging          = false;
    db_resizing          = false;
    db_col_resizing      = false;
    db_listpane_resizing = false;
    db_search_focused    = false;
    db_dropdown_chip     = -1;
    IN_Activate();
}

/* Pre-flight check: does the map the demo references actually exist
 * on disk? Returns true when the map is available OR when we can't
 * tell (empty / unknown map name — fall through to the engine's own
 * error handling). Returns false only when we can PROVE the map is
 * missing, so the caller can short-circuit playback with a clear
 * user-facing message instead of the confusing "Invalid quake path"
 * the FS layer emits after the map load fails. */
static bool db_demo_map_available(const di_entry_t *e, char *out_map,
                                  size_t out_size)
{
    if (e && e->mod && *e->mod && Q_stricmp(e->mod, FS_ActiveGame())) return true;
    if (out_map && out_size) out_map[0] = 0;
    if (!e || !e->map || !e->map[0])
        return true;                 /* unknown map — can't pre-check */

    char path[MAX_QPATH];
    Q_snprintf(path, sizeof(path), "maps/%s.bsp", e->map);
    if (FS_FileExists(path))
        return true;

    if (out_map && out_size)
        Q_strlcpy(out_map, e->map, out_size);
    return false;
}

/* Q2PRO-X 2026-04-28 v2: collect missing additional map segments
 * (segments past the primary one) into `out_csv`.  The primary
 * map's availability is checked separately by db_demo_map_available
 * and BLOCKS playback; additional segments only WARN — the first
 * segment may still be watchable even if a later transition fails.
 * Returns the number of missing additional segments (0 on success
 * or single-map demos). */
static int db_demo_missing_additional_maps(const di_entry_t *e,
                                           char *out_csv, size_t out_size)
{
    if (e && e->mod && *e->mod && Q_stricmp(e->mod, FS_ActiveGame())) return 0;
    if (out_csv && out_size) out_csv[0] = 0;
    if (!e || !e->maps || !e->maps[0])
        return 0;
    int missing = 0;
    char path[MAX_QPATH];
    const char *p = e->maps;
    while (*p) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char tok[MAX_QPATH];
        if (len >= sizeof(tok)) len = sizeof(tok) - 1;
        memcpy(tok, p, len);
        tok[len] = '\0';
        /* Skip the primary — already covered by db_demo_map_available. */
        if (tok[0] && (!e->map || Q_stricmp(tok, e->map) != 0)) {
            Q_snprintf(path, sizeof(path), "maps/%s.bsp", tok);
            if (!FS_FileExists(path)) {
                if (out_csv && out_size) {
                    size_t cur = strlen(out_csv);
                    size_t need = (cur ? 2 : 0) + len;
                    if (cur + need + 1 < out_size) {
                        if (cur) {
                            out_csv[cur++] = ',';
                            out_csv[cur++] = ' ';
                        }
                        memcpy(out_csv + cur, tok, len);
                        out_csv[cur + len] = '\0';
                    }
                }
                missing++;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return missing;
}

static void db_play_selected(void)
{
    /* Group rows are not playable; `db_view_demo` returns NULL for
     * those, which short-circuits the rest of the function. */
    const di_entry_t *e = db_view_demo(db_selected);
    if (!e || !e->path || !e->path[0]) return;

    /* Pre-flight: if we can prove the map is missing, tell the user
     * clearly instead of letting the engine print "Invalid quake
     * path" for the demo file itself — that error comes from a
     * follow-up FS attempt after the map load fails and is
     * misleading ("the demo is fine, the map isn't"). */
    char missing_map[MAX_QPATH];
    if (!db_demo_map_available(e, missing_map, sizeof(missing_map))) {
        char msg[256];
        /* Q2PRO-X 2026-04-26: status bar / console message localized.
         * The CP1251 dual-atlas path (`db_draw_text` → `db_draw_glyphs`)
         * handles RU rendering; the prior ASCII-only restriction is
         * obsolete on the status bar side. */
        Q_snprintf(msg, sizeof(msg),
                   db_L_missing_map_fmt(),
                   missing_map, missing_map);
        Com_Printf("%s\n", msg);
        db_set_status_msg(msg);
        return;
    }

    /* Q2PRO-X 2026-04-28 v2: warn-but-allow when later map segments
     * are missing.  Per TZ §8.8 the primary map's absence still
     * blocks playback, but a missing later segment is not a reason
     * to refuse the whole demo — the first segment may still be
     * watchable.  Surface the missing segment list via the status
     * bar + console. */
    char missing_extras[256];
    if (db_demo_missing_additional_maps(e, missing_extras,
                                        sizeof(missing_extras)) > 0) {
        char wmsg[320];
        Q_snprintf(wmsg, sizeof(wmsg),
                   db_lang_is_ru()
                     ? "Внимание: отсутствуют поздние карты сегментов: %s"
                     : "Warning: missing later map segment(s): %s",
                   missing_extras);
        Com_Printf("%s\n", wmsg);
        db_set_status_msg(wmsg);
        /* Continue with playback — primary map IS available. */
    }

    /* Drop the leading "demos/" the legacy `demo` command expects the
     * basename-or-relative form; it handles the lookup either way. */
    const char *p = e->path;
    if (!Q_strncasecmp(p, "demos/", 6))
        p += 6;
    Cbuf_AddText(&cmd_buffer, va("demo \"%s\"\n", p));
    db_close();
}

/* Q2PRO-X Patch-2: build a playback queue from the current
 * selection set in the browser's current filtered/sorted visible
 * order, then start item 0. The playlist module takes over after
 * this call — see demo_playlist.c for the queue lifecycle. */
static void db_play_selected_queue(void)
{
    if (PL_SelectedCount() <= 0)
        return;
    /* Walk the active VIEW row order — that is what the user sees and
     * therefore the order they expect the queue to play in.  Group
     * rows never enter the queue (db_view_demo returns NULL for them). */
    const char **ordered = Z_Malloc(sizeof(const char *) * db_view_row_count);
    int ordered_count = 0;
    for (int vrow = 0; vrow < db_view_row_count; vrow++) {
        const di_entry_t *e = db_view_demo(vrow);
        if (!e || !e->path || !e->path[0]) continue;
        if (PL_IsSelected(e->path))
            ordered[ordered_count++] = e->path;
    }
    if (ordered_count > 0) {
        PL_BuildQueueFromOrderedPaths(ordered, ordered_count);
    }
    Z_Free(ordered);
    db_close();
}

/* Shift-translate a printable key to its uppercase / shifted form.
 * Inline fast path so the input handler does not have to call out to
 * the engine's full-fat translator. Mirrors the subset serverbrowser.c
 * uses for inline char insertion, plus a handful of extras. */
static int db_shift_translate(int ch)
{
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 'A';
    switch (ch) {
    case '1': return '!';
    case '2': return '@';
    case '3': return '#';
    case '4': return '$';
    case '5': return '%';
    case '6': return '^';
    case '7': return '&';
    case '8': return '*';
    case '9': return '(';
    case '0': return ')';
    case '-': return '_';
    case '=': return '+';
    case '[': return '{';
    case ']': return '}';
    case '\\': return '|';
    case ';': return ':';
    case '\'': return '"';
    case ',': return '<';
    case '.': return '>';
    case '/': return '?';
    case '`': return '~';
    default:  return ch;
    }
}

/* Insert a printable character into the currently-focused buffer:
 * chip dropdown filter when a dropdown is open, else the main search
 * buffer when the search field is focused. Always run from
 * DB_KeyEvent — this is how we get around the fact that Key_Event's
 * char-synth pipeline at line 1060+ never fires while the key hits
 * a bind in KEY_GAME state. Same trick serverbrowser.c uses at
 * SB_KeyEvent lines 2462-2488. */
static void db_insert_char(int ch)
{
    if (ch < 32 || ch > 126) return;
    if (Key_IsDown(K_SHIFT))
        ch = db_shift_translate(ch);

    if (db_dropdown_chip >= 0) {
        if (db_dropdown_filter_len + 1 >= (int)sizeof(db_dropdown_filter))
            return;
        db_dropdown_filter[db_dropdown_filter_len++] = (char)ch;
        db_dropdown_filter[db_dropdown_filter_len]   = 0;
        db_dropdown_rebuild_filtered();
        return;
    }

    if (db_search_focused) {
        if (db_search_len + 1 >= DB_MAX_SEARCH - 1)
            return;
        /* Insert at the cursor position — keep the tail intact
         * and shift it right by one. Cursor advances past the
         * newly inserted char so the next key continues
         * appending in order. */
        if (db_search_cursor < 0)                db_search_cursor = 0;
        if (db_search_cursor > db_search_len)    db_search_cursor = db_search_len;
        memmove(&db_search_buf[db_search_cursor + 1],
                &db_search_buf[db_search_cursor],
                db_search_len - db_search_cursor + 1);
        db_search_buf[db_search_cursor] = (char)ch;
        db_search_len++;
        db_search_cursor++;
        db_search_dirty = true;
    }
}

/* Ctrl+V paste helper — copies printable clipboard chars into
 * the search buffer at the current cursor position. Non-printable
 * bytes map to '?' or spaces (\n / \r / \t → ' ') so the pasted
 * result stays a valid single-line query. Mirrors the sibling
 * SB_PasteSearch / cb_paste_search helpers. */
static void db_paste_search(char *(*get_clipboard)(void))
{
    if (!get_clipboard) return;
    if (!db_search_focused) return;
    char *cbd = get_clipboard();
    if (!cbd) return;

    if (db_search_cursor < 0)                db_search_cursor = 0;
    if (db_search_cursor > db_search_len)    db_search_cursor = db_search_len;

    for (char *p = cbd; *p && db_search_len + 1 < DB_MAX_SEARCH - 1; p++) {
        int c = (unsigned char)*p;
        if (c == '\n' || c == '\r' || c == '\t')
            c = ' ';
        else if (c < 32 || c > 126)
            c = '?';
        memmove(&db_search_buf[db_search_cursor + 1],
                &db_search_buf[db_search_cursor],
                db_search_len - db_search_cursor + 1);
        db_search_buf[db_search_cursor] = (char)c;
        db_search_len++;
        db_search_cursor++;
    }
    db_search_dirty = true;
}

/* Toggle the active sort column. Clicking the same header flips
 * direction; clicking a different header switches the key and resets
 * to the sensible default direction for that column. */
static void db_toggle_sort(db_sort_col_t key)
{
    if (db_sort_col == key) {
        db_sort_dir = -db_sort_dir;
    } else {
        db_sort_col = key;
        /* filename/type/map/pov default ascending; size/date default
         * descending (newest/biggest first feels natural). */
        switch (key) {
        case DB_SORT_SIZE:
        case DB_SORT_DATE:
            db_sort_dir = -1;
            break;
        default:
            db_sort_dir = 1;
            break;
        }
    }
    db_search_dirty = true;
}

bool DB_KeyEvent(int key, bool down)
{
    if (!db_visible) return false;
    if (!down) {
        /* End active drags on mouse-button-up. All other key-up
         * events are still swallowed so they never reach game bind
         * `-cmd` handlers while the overlay is visible — otherwise
         * a WASD release during demo playback would fire
         * `-forward` etc. against the demo-play session. */
        if (db_dragging || db_resizing || db_col_resizing ||
            db_listpane_resizing || db_scrollbar_dragging ||
            db_sel_active) {
            if (key == K_MOUSE1) {
                if (db_dragging || db_resizing)
                    db_save_geometry();
                db_dragging           = false;
                db_resizing           = false;
                db_col_resizing       = false;
                db_listpane_resizing  = false;
                db_scrollbar_dragging = false;
                if (db_sel_active) {
                    db_sel_active = false;
                    /* Non-degenerate drag → finalised selection that
                     * Ctrl+C can now read. A zero-length drag (click
                     * with no movement) leaves db_sel_has = false so
                     * Ctrl+C falls through to Ctrl+A behaviour if
                     * the user wants full-panel copy. */
                    if (db_sel_anc_frag != db_sel_foc_frag ||
                        db_sel_anc_glyph != db_sel_foc_glyph)
                        db_sel_has = true;
                }
            }
        }
        return true;
    }

    int mx, my;
    db_get_hud_mouse(&mx, &my);
    bool fs_on = db_fullscreen_on();

    /* If the suggestion dropdown is open, it consumes most input —
     * filter edits, list nav, and pick. */
    if (db_dropdown_chip >= 0) {
        switch (key) {
        case K_ESCAPE:
            db_dropdown_close();
            return true;
        case K_BACKSPACE:
            if (db_dropdown_filter_len > 0) {
                db_dropdown_filter[--db_dropdown_filter_len] = 0;
                db_dropdown_rebuild_filtered();
            }
            return true;
        case K_ENTER:
        case K_KP_ENTER:
            /* First filtered match wins; if nothing matches do
             * nothing. */
            if (db_dropdown_filtered_count > 0) {
                int si = db_dropdown_filtered[0];
                Q_strlcpy(db_chips[db_dropdown_chip].value,
                          db_suggest_vals[si], DB_CHIP_MAX_VAL);
                db_dropdown_close();
                db_search_dirty = true;
            }
            return true;
        case K_MOUSE1: {
            if (!db_point_in(mx, my, db_dropdown_x, db_dropdown_y,
                             db_dropdown_w, db_dropdown_h)) {
                db_dropdown_close();
                /* Let the click through to whatever is behind. */
                break;
            }
            if (db_dropdown_hover == -2) {
                db_chips[db_dropdown_chip].value[0] = 0;
                db_dropdown_close();
                db_search_dirty = true;
                return true;
            }
            if (db_dropdown_hover >= 0 &&
                db_dropdown_hover < db_suggest_count) {
                Q_strlcpy(db_chips[db_dropdown_chip].value,
                          db_suggest_vals[db_dropdown_hover],
                          DB_CHIP_MAX_VAL);
                db_dropdown_close();
                db_search_dirty = true;
                return true;
            }
            return true;
        }
        case K_MWHEELUP:
            db_dropdown_scroll -= 3;
            if (db_dropdown_scroll < 0) db_dropdown_scroll = 0;
            return true;
        case K_MWHEELDOWN:
            db_dropdown_scroll += 3;
            if (db_dropdown_scroll > db_dropdown_filtered_count)
                db_dropdown_scroll = db_dropdown_filtered_count;
            return true;
        default:
            /* Insert printable chars directly into the dropdown
             * filter — same trick SB uses at serverbrowser.c:2471.
             * Key_Event's char-synth pipeline is unreachable here
             * because the overlay branch above already returned. */
            if (key >= 32 && key < 127)
                db_insert_char(key);
            return true;
        }
    }

    /* When the search field is focused, typing edits it with
     * full single-line editor semantics: LEFT/RIGHT move cursor,
     * HOME/END jump, BACKSPACE deletes to the left, DEL deletes
     * to the right, Ctrl+V pastes the clipboard at cursor.
     * Enter / Esc still fall through to list navigation so the
     * user can type a query and immediately hit Enter to play. */
    if (db_search_focused) {
        switch (key) {
        case K_ESCAPE:
            db_search_focused = false;
            return true;
        case K_BACKSPACE:
            if (db_search_cursor > 0) {
                memmove(&db_search_buf[db_search_cursor - 1],
                        &db_search_buf[db_search_cursor],
                        db_search_len - db_search_cursor + 1);
                db_search_cursor--;
                db_search_len--;
                db_search_dirty = true;
            }
            return true;
        case K_DEL:
            if (db_search_cursor < db_search_len) {
                memmove(&db_search_buf[db_search_cursor],
                        &db_search_buf[db_search_cursor + 1],
                        db_search_len - db_search_cursor);
                db_search_len--;
                db_search_dirty = true;
            }
            return true;
        case K_LEFTARROW:
            if (db_search_cursor > 0) db_search_cursor--;
            return true;
        case K_RIGHTARROW:
            if (db_search_cursor < db_search_len) db_search_cursor++;
            return true;
        case K_HOME:
            db_search_cursor = 0;
            return true;
        case K_END:
            db_search_cursor = db_search_len;
            return true;
        default:
            if ((key == 'v' || key == 'V') && Key_IsDown(K_CTRL)) {
                if (vid && vid->get_clipboard_data)
                    db_paste_search(vid->get_clipboard_data);
                return true;
            }
            if (key >= 32 && key < 127) {
                /* Insert directly — Key_Event's char-synth path
                 * is unreachable from here because the overlay
                 * branch returns before the synth step. */
                db_insert_char(key);
                return true;
            }
            break;
        }
    }

    /* Ctrl+C / Ctrl+A on the detail-pane selection. Checked before
     * the main switch so they trigger even while list navigation
     * keys are otherwise consuming input. Mirrors the cvar
     * browser's clipboard shortcuts on its own detail pane. */
    if (Key_IsDown(K_CTRL) && (key == 'c' || key == 'C')) {
        if (!db_sel_has)
            db_select_all();   /* no selection → copy the full info panel */
        db_copy_selection_text();
        return true;
    }
    if (Key_IsDown(K_CTRL) && (key == 'a' || key == 'A')) {
        db_select_all();
        return true;
    }

    switch (key) {
    case K_ESCAPE: {
        /* Q2PRO-X: ESC at the top-level (no popup, no search-focus —
         * those branches are already handled above) closes the
         * browser AND, if a demo is playing in the background,
         * surfaces the menu so the demo pauses (autopause via
         * cl_paused/sv_paused → CL_CheckForPause aggregator).
         * Without the menu open the demo would just keep running
         * silently behind the now-closed browser.
         *
         * Q2PRO-X 2026-04-26: prefer UIMENU_GAME when the client is
         * actively playing (matches global ESC and DP_KeyEvent ESC
         * routing).  Fall back to UIMENU_MAIN only outside active
         * gameplay/demo context. */
        bool demo_active = cls.demo.playback || MVD_IsDemoPlaying();
        db_close();
        if (demo_active)
            UI_OpenMenu(cls.state >= ca_active ? UIMENU_GAME : UIMENU_MAIN);
        return true;
    }
    case K_UPARROW:
        if (db_selected > 0) {
            db_selected--;
            if (db_selected < db_scroll) db_scroll = db_selected;
            db_detail_scroll = 0;
        }
        return true;
    case K_DOWNARROW:
        if (db_selected + 1 < db_view_row_count) {
            db_selected++;
            int max_rows = (db_list_h - db_list_hdr_h) / db_row_h;
            if (db_selected >= db_scroll + max_rows)
                db_scroll = db_selected - max_rows + 1;
            db_detail_scroll = 0;
        }
        return true;
    case K_PGUP:
        db_selected -= db_visible_rows;
        if (db_selected < 0) db_selected = 0;
        db_scroll = db_selected;
        db_detail_scroll = 0;
        return true;
    case K_PGDN:
        db_selected += db_visible_rows;
        if (db_selected >= db_view_row_count)
            db_selected = db_view_row_count - 1;
        {
            int max_rows = (db_list_h - db_list_hdr_h) / db_row_h;
            if (db_selected >= db_scroll + max_rows)
                db_scroll = db_selected - max_rows + 1;
        }
        db_detail_scroll = 0;
        return true;
    case K_HOME:
        db_selected = 0; db_scroll = 0; db_detail_scroll = 0;
        return true;
    case K_END:
        db_selected = db_view_row_count - 1;
        {
            int max_rows = (db_list_h - db_list_hdr_h) / db_row_h;
            db_scroll = db_max(0, db_view_row_count - max_rows);
        }
        db_detail_scroll = 0;
        return true;
    case K_MWHEELUP:
        db_scroll -= 3;
        if (db_scroll < 0) db_scroll = 0;
        return true;
    case K_MWHEELDOWN: {
        db_scroll += 3;
        int max_rows = (db_list_h - db_list_hdr_h) / db_row_h;
        int max_scroll = db_max(0, db_view_row_count - max_rows);
        if (db_scroll > max_scroll) db_scroll = max_scroll;
        return true;
    }
    case K_ENTER:
    case K_KP_ENTER:
        /* Group rows: Enter expands or collapses (plus rebuild the
         * view layout so children appear/disappear). */
        if (db_selected >= 0 && db_selected < db_view_row_count &&
            db_view_rows[db_selected].type == DB_ROW_GROUP) {
            char saved[MAX_OSPATH];
            db_capture_selected_path(saved, sizeof(saved));
            char key[256];
            Q_strlcpy(key, db_view_rows[db_selected].key, sizeof(key));
            db_key_toggle_expanded(key);
            db_rebuild_view();
            /* Restore selection — for groups the path is empty so
             * we need to re-find by group key. */
            if (saved[0]) {
                db_restore_selected_path(saved);
            } else {
                /* Find the group with the matching key. */
                for (int i = 0; i < db_view_row_count; i++) {
                    if (db_view_rows[i].type == DB_ROW_GROUP &&
                        !strcmp(db_view_rows[i].key, key)) {
                        db_selected = i;
                        break;
                    }
                }
            }
            return true;
        }
        /* Q2PRO-X Patch-2 round 5: Enter behaviour is selection-
         * aware. When the user has ticked at least one checkbox
         * the obvious thing is to play that queue, not the
         * focused-only row — otherwise building a playlist and
         * hitting Enter "to play" would surprise with a single
         * demo. Shift+Enter is kept as an explicit "play queue"
         * alias for muscle memory. */
        if (PL_SelectedCount() > 0) {
            db_play_selected_queue();
        } else {
            db_play_selected();
        }
        return true;
    case K_LEFTARROW:
        /* Collapse the selected expanded group, otherwise no-op
         * (could move to parent group in a future polish). */
        if (db_selected >= 0 && db_selected < db_view_row_count &&
            db_view_rows[db_selected].type == DB_ROW_GROUP &&
            db_view_rows[db_selected].expanded) {
            char key[256];
            Q_strlcpy(key, db_view_rows[db_selected].key, sizeof(key));
            db_key_set_expanded(key, false);
            db_rebuild_view();
            for (int i = 0; i < db_view_row_count; i++) {
                if (db_view_rows[i].type == DB_ROW_GROUP &&
                    !strcmp(db_view_rows[i].key, key)) {
                    db_selected = i;
                    break;
                }
            }
        }
        return true;
    case K_RIGHTARROW:
        /* Expand the selected collapsed group. */
        if (db_selected >= 0 && db_selected < db_view_row_count &&
            db_view_rows[db_selected].type == DB_ROW_GROUP &&
            !db_view_rows[db_selected].expanded) {
            char key[256];
            Q_strlcpy(key, db_view_rows[db_selected].key, sizeof(key));
            db_key_set_expanded(key, true);
            db_rebuild_view();
            for (int i = 0; i < db_view_row_count; i++) {
                if (db_view_rows[i].type == DB_ROW_GROUP &&
                    !strcmp(db_view_rows[i].key, key)) {
                    db_selected = i;
                    break;
                }
            }
        }
        return true;
    case K_SPACE:
        /* Q2PRO-X Patch-2 round 4: toggle the focused row's
         * playlist checkbox without leaving the keyboard.
         * Reachable here only when the search field is NOT
         * focused (search-focus branch above catches space as
         * a typed character) and no chip dropdown is open —
         * both of those paths consume their own input first. */
        {
            /* Group rows are no-op for Space (db_view_demo returns NULL). */
            const di_entry_t *e = db_view_demo(db_selected);
            if (e && e->path && e->path[0]) {
                PL_ToggleSelection(e->path);
            }
        }
        return true;
    case 'f': case 'F': {
        /* Toggle favorite on the selected demo leaf (any tab).
         * Only fires when the search field is NOT focused — the
         * search-focused branch above catches `f` as a typed
         * character. Group rows are no-op.
         *
         * Multi-select: if any rows are checkbox-selected, walk the
         * visible demo leaves and Add (if any are not yet favorites)
         * or Remove (otherwise) — same mode resolution as the button. */
        char saved[MAX_OSPATH] = "";
        const di_entry_t *focus = db_view_demo(db_selected);
        if (focus && focus->path)
            Q_strlcpy(saved, focus->path, sizeof(saved));

        if (PL_SelectedCount() > 0) {
            bool any_not_fav = false;
            for (int i = 0; i < db_view_row_count; i++) {
                const di_entry_t *ee = db_view_demo(i);
                if (!ee || !ee->path) continue;
                if (!PL_IsSelected(ee->path)) continue;
                if (!DBS_IsFavorite(ee->path)) {
                    any_not_fav = true;
                    break;
                }
            }
            bool action_add = any_not_fav;
            int touched = 0;
            for (int i = 0; i < db_view_row_count; i++) {
                const di_entry_t *ee = db_view_demo(i);
                if (!ee || !ee->path || !ee->path[0]) continue;
                if (!PL_IsSelected(ee->path)) continue;
                DBS_SetFavorite(ee->path, action_add);
                touched++;
            }
            Com_Printf(db_L_fav_log_fmt(),
                       action_add ? db_L_fav_added_word() : db_L_fav_removed_word(),
                       touched, db_L_fav_count_plural(touched));
            db_rebuild_view();
            if (saved[0])
                db_restore_selected_path(saved);
            if (db_selected >= db_view_row_count)
                db_selected = db_view_row_count - 1;
            if (db_selected < 0 && db_view_row_count > 0)
                db_selected = 0;
        } else if (focus && focus->path && focus->path[0]) {
            DBS_ToggleFavorite(saved);
            db_rebuild_view();
            db_restore_selected_path(saved);
        }
        return true;
    }
    case K_DEL:
    case K_BACKSPACE:
        /* In the Favorites tab Del/Backspace removes from favorites.
         * Other tabs: no-op (the search-focused branch handles them
         * as edit keys).
         *
         * Multi-select: if any rows are checkbox-selected, remove
         * all of them; otherwise remove the focused row only. */
        if (db_view_kind == DB_VIEW_FAVORITES) {
            char saved[MAX_OSPATH] = "";
            const di_entry_t *focus = db_view_demo(db_selected);
            if (focus && focus->path)
                Q_strlcpy(saved, focus->path, sizeof(saved));

            if (PL_SelectedCount() > 0) {
                int touched = 0;
                for (int i = 0; i < db_view_row_count; i++) {
                    const di_entry_t *ee = db_view_demo(i);
                    if (!ee || !ee->path || !ee->path[0]) continue;
                    if (!PL_IsSelected(ee->path)) continue;
                    DBS_SetFavorite(ee->path, false);
                    touched++;
                }
                Com_Printf(db_L_fav_removed_fmt(),
                           touched, db_L_fav_count_plural(touched));
                db_rebuild_view();
                if (saved[0])
                    db_restore_selected_path(saved);
            } else if (focus && focus->path && focus->path[0]) {
                DBS_SetFavorite(saved, false);
                db_rebuild_view();
            }
            /* The selected row(s) may be gone from this view — fall
             * back to a nearby row. */
            if (db_selected >= db_view_row_count)
                db_selected = db_view_row_count - 1;
            if (db_selected < 0 && db_view_row_count > 0)
                db_selected = 0;
        }
        return true;
    case 'r': case 'R':
        /* Only fire the rebuild shortcut when the search field is
         * NOT being typed into — the letter character flows to
         * DB_CharEvent separately when the search is focused.
         * Either way the key is consumed here so it never reaches
         * game binds (which would trigger "weapprev" etc. during
         * demo playback). */
        if (!db_search_focused && db_dropdown_chip < 0) {
            /* Paths will change identity across a rebuild — drop
             * the selection set so stale ticks don't ghost onto
             * unrelated entries. Queue already in flight (if any)
             * persists so the user's current playback isn't
             * disturbed. */
            PL_ClearSelection();
            DI_Rebuild();
            db_search_dirty = true;
        }
        return true;
    case K_F5:
        PL_ClearSelection();
        DI_Refresh();
        db_search_dirty = true;
        return true;
    case K_MOUSE1: {
        if (db_point_in(mx, my, db_index_auto_x, db_index_y, db_index_auto_w, db_index_h)) {
            bool enabled = !db_index_autoscan->integer;
            Cvar_UserSet("cl_demo_index_autoscan", enabled ? "1" : "0");
            if (enabled) DI_BrowserOpened();
            return true;
        }
        if (db_point_in(mx, my, db_index_refresh_x, db_index_y, db_index_refresh_w, db_index_h)) {
            // Manual refresh works with autoscan off; busy clicks do not queue jobs.
            if (!DI_IsRebuilding()) DI_Refresh();
            return true;
        }
        /* Close button. */
        if (db_point_in(mx, my, db_close_x, db_close_y, db_close_w, db_close_h)) {
            db_close();
            return true;
        }
        /* Gear button — open Q2PRO-X / Demo Browser settings page. */
        if (db_point_in(mx, my, db_cfg_x, db_cfg_y, db_cfg_w, db_cfg_h)) {
            db_open_settings_menu();
            return true;
        }
        /* Fullscreen toggle. */
        if (db_point_in(mx, my, db_fs_x, db_fs_y, db_fs_w, db_fs_h)) {
            if (cl_demo_browser_fullscreen)
                Cvar_Set("cl_demo_browser_fullscreen",
                         cl_demo_browser_fullscreen->integer ? "0" : "1");
            return true;
        }
        /* Q2PRO-X 2026-04-26 follow-up: "Clear selection" button —
         * hit-tested BEFORE the play-selected pill (the rects are
         * adjacent, so play-sel hit-test would otherwise shadow this
         * one if the user clicks near the boundary).  Action is
         * narrow on purpose: PL_ClearSelection() only.  Search,
         * active chips, active tab, focused row, detail-pane text
         * selection, and the playback queue all stay untouched. */
        if (db_selclear_w > 0 &&
            db_point_in(mx, my, db_selclear_x, db_selclear_y,
                        db_selclear_w, db_selclear_h)) {
            PL_ClearSelection();
            return true;
        }
        /* Q2PRO-X Patch-2: "play selected (N)" pill click —
         * build the queue in the current visible order and start
         * item 0. Only active when selection is non-empty. */
        if (PL_SelectedCount() > 0 &&
            db_point_in(mx, my, db_playsel_x, db_playsel_y,
                        db_playsel_w, db_playsel_h)) {
            db_play_selected_queue();
            return true;
        }
        /* Resize grip — disabled while fullscreen. */
        if (!fs_on &&
            db_point_in(mx, my, db_grip_x, db_grip_y, db_grip, db_grip)) {
            db_resizing = true;
            db_resize_start_mx = mx;
            db_resize_start_my = my;
            db_resize_start_w  = db_win_w;
            db_resize_start_h  = db_win_h;
            return true;
        }
        /* Row-list scrollbar — thumb grab vs empty-track click. A
         * click on empty track jumps the thumb one page toward the
         * click; dragging the thumb scrolls continuously.  Skip
         * entirely when the scrollbar is hidden (thumb_h == 0) so
         * clicks in the empty lane fall through to other handlers. */
        if (db_scrollbar_w > 0 && db_scrollbar_thumb_h > 0 &&
            db_point_in(mx, my, db_scrollbar_x, db_scrollbar_y,
                        db_scrollbar_w, db_scrollbar_h)) {
            if (my >= db_scrollbar_thumb_y &&
                my <  db_scrollbar_thumb_y + db_scrollbar_thumb_h) {
                db_scrollbar_dragging    = true;
                db_scrollbar_drag_offset = my - db_scrollbar_thumb_y;
            } else {
                int rows_visible = (db_list_h - db_list_hdr_h) / db_row_h;
                if (rows_visible < 1) rows_visible = 1;
                int scroll_range = db_max(0, db_view_row_count - rows_visible);
                int page = db_max(1, rows_visible - 1);
                if (my < db_scrollbar_thumb_y)
                    db_scroll -= page;
                else
                    db_scroll += page;
                if (db_scroll < 0) db_scroll = 0;
                if (db_scroll > scroll_range) db_scroll = scroll_range;
            }
            return true;
        }
        /* Tab clicks — switches active view, preserves selected
         * demo path across the rebuild when possible. */
        for (int t = 0; t < DB_VIEW_COUNT; t++) {
            if (db_point_in(mx, my, db_tab_x[t], db_tab_row_y[t],
                            db_tab_w[t], db_tab_item_h)) {
                db_set_view((db_view_kind_t)t);
                return true;
            }
        }
        /* Detail-pane Add-to-Fav / Remove-Fav button.
         *
         * Multi-select extension: when the playlist has any checkbox
         * selection, apply the action to ALL checked demo leaves at
         * once (matches the "play selected (N)" pattern).  Action
         * mode is the same one rendered on the button label —
         * "Add" if any selected non-favorites exist, otherwise
         * "Remove". */
        if (db_fav_btn_w > 0 &&
            db_point_in(mx, my, db_fav_btn_x, db_fav_btn_y,
                        db_fav_btn_w, db_fav_btn_h)) {
            char saved[MAX_OSPATH];
            db_capture_selected_path(saved, sizeof(saved));

            int multi_n = PL_SelectedCount();
            if (multi_n > 0) {
                /* Re-derive the mode here in case label state lags
                 * a frame.  Walks visible demo leaves once. */
                bool any_not_fav = false;
                for (int i = 0; i < db_view_row_count; i++) {
                    const di_entry_t *ee = db_view_demo(i);
                    if (!ee || !ee->path) continue;
                    if (!PL_IsSelected(ee->path)) continue;
                    if (!DBS_IsFavorite(ee->path)) {
                        any_not_fav = true; break;
                    }
                }
                bool action_add = any_not_fav;
                int touched = 0;
                for (int i = 0; i < db_view_row_count; i++) {
                    const di_entry_t *ee = db_view_demo(i);
                    if (!ee || !ee->path || !ee->path[0]) continue;
                    if (!PL_IsSelected(ee->path)) continue;
                    DBS_SetFavorite(ee->path, action_add);
                    touched++;
                }
                /* Q2PRO-X 2026-04-26 follow-up: same localized helper
                 * pair the keyboard path uses (was previously
                 * hard-coded English here). */
                Com_Printf(db_L_fav_log_fmt(),
                           action_add ? db_L_fav_added_word()
                                      : db_L_fav_removed_word(),
                           touched, db_L_fav_count_plural(touched));
                db_rebuild_view();
                db_restore_selected_path(saved);
                if (db_selected < 0 && db_view_row_count > 0)
                    db_selected = 0;
                return true;
            }

            const di_entry_t *e = db_view_demo(db_selected);
            if (e && e->path && e->path[0]) {
                Q_strlcpy(saved, e->path, sizeof(saved));
                DBS_ToggleFavorite(saved);
                db_rebuild_view();
                db_restore_selected_path(saved);
                if (db_selected < 0 && db_view_row_count > 0)
                    db_selected = 0;
            }
            return true;
        }
        /* Chip clicks — check close sub-rect first, then the chip body. */
        for (int i = 0; i < DB_CHIP_COUNT; i++) {
            db_chip_t *c = &db_chips[i];
            if (c->value[0] && db_point_in(mx, my, c->close_x, c->y,
                                           c->close_w, c->h)) {
                c->value[0] = 0;
                db_search_dirty = true;
                return true;
            }
            if (db_point_in(mx, my, c->x, c->y, c->w, c->h)) {
                if (i == DB_CHIP_TYPE) {
                    /* Type chip is a quick two-option toggle, not a
                     * dropdown — cycle empty → dm2 → mvd2 → empty. The
                     * [x] sub-rect above still clears to empty in one
                     * click, matching the other chips. */
                    if (!c->value[0])
                        Q_strlcpy(c->value, "dm2", DB_CHIP_MAX_VAL);
                    else if (!Q_stricmp(c->value, "dm2"))
                        Q_strlcpy(c->value, "mvd2", DB_CHIP_MAX_VAL);
                    else
                        c->value[0] = 0;
                    db_search_dirty = true;
                    return true;
                }
                if (db_dropdown_chip == i) {
                    db_dropdown_close();
                } else {
                    db_dropdown_open(i);
                }
                return true;
            }
        }
        /* Search field click — clear sub-rect takes precedence. */
        if (db_search_len > 0 &&
            db_point_in(mx, my, db_search_clr_x, db_search_y,
                        db_search_clr_w, db_search_h)) {
            db_search_buf[0] = 0;
            db_search_len = 0;
            db_search_cursor = 0;
            db_search_dirty = true;
            return true;
        }
        if (db_point_in(mx, my, db_search_x, db_search_y,
                        db_search_w, db_search_h)) {
            db_search_focused = true;
            /* Position caret near the click — map pixel offset
             * from the text start to a glyph index, clamp into
             * valid range. */
            int rel = mx - (db_search_x + 4);
            int cur = rel / db_font_w;
            if (cur < 0)             cur = 0;
            if (cur > db_search_len) cur = db_search_len;
            db_search_cursor = cur;
            return true;
        } else {
            db_search_focused = false;
        }
        /* Column splitters — vertical strip at the right edge of each
         * header column (except the last). Dragging one of these
         * moves width between the left column and the right
         * neighbour so the total list width stays constant. Takes
         * precedence over the header sort click because the hit
         * zone is the very edge of the column. */
        if (db_point_in(mx, my, db_list_x, db_list_hdr_y,
                        db_list_w, db_list_hdr_h)) {
            const int splitter_hit = db_max(3, db_font_w / 2);
            for (int i = 0; i < DB_SORT_COUNT - 1; i++) {
                int edge = db_columns[i].x + db_columns[i].w;
                if (mx >= edge - splitter_hit && mx <= edge + splitter_hit) {
                    db_col_resizing               = true;
                    db_col_resize_idx             = i;
                    db_col_resize_start_mx        = mx;
                    db_col_resize_start_w_left    = db_columns[i].w;
                    db_col_resize_start_w_right   = db_columns[i + 1].w;
                    return true;
                }
            }
            /* No splitter hit — fall through to sort toggle. */
            for (int i = 0; i < DB_SORT_COUNT; i++) {
                if (db_point_in(mx, my, db_columns[i].x, db_list_hdr_y,
                                db_columns[i].w, db_list_hdr_h)) {
                    db_toggle_sort(db_columns[i].sort_key);
                    return true;
                }
            }
            return true;
        }

        /* List / detail splitter — vertical strip between the two
         * panes. Only active when the detail pane is visible. */
        if (cl_demo_browser_show_details &&
            cl_demo_browser_show_details->integer != 0 &&
            db_detail_w > 0) {
            int split_x   = db_list_x + db_list_w;
            int split_hit = db_max(3, db_pad / 2 + 2);
            if (mx >= split_x - split_hit && mx <= split_x + split_hit &&
                my >= db_list_y && my < db_list_y + db_list_h) {
                db_listpane_resizing          = true;
                db_listpane_resize_start_mx   = mx;
                db_listpane_resize_start_w    = db_list_w;
                return true;
            }
        }
        /* List row click. */
        if (db_point_in(mx, my, db_list_x, db_list_hdr_y + db_list_hdr_h,
                        db_list_w, db_list_h - db_list_hdr_h)) {
            int row = (my - (db_list_hdr_y + db_list_hdr_h)) / db_row_h;
            int idx = db_scroll + row;
            if (idx >= 0 && idx < db_view_row_count) {
                /* Group rows: click toggles expansion + selects. */
                if (db_view_rows[idx].type == DB_ROW_GROUP) {
                    char key[256];
                    Q_strlcpy(key, db_view_rows[idx].key, sizeof(key));
                    db_key_toggle_expanded(key);
                    db_rebuild_view();
                    for (int i = 0; i < db_view_row_count; i++) {
                        if (db_view_rows[i].type == DB_ROW_GROUP &&
                            !strcmp(db_view_rows[i].key, key)) {
                            db_selected = i;
                            break;
                        }
                    }
                    return true;
                }
                const di_entry_t *re = db_view_demo(idx);
                /* Q2PRO-X Patch-2: click inside the filename
                 * column's checkbox gutter toggles the entry's
                 * playlist selection state without changing focus
                 * or playing anything.  Group rows have no checkbox
                 * (re == NULL) and fall through to selection. */
                int cb_x = db_columns[DB_SORT_FILENAME].x;
                int cb_s = db_font_h + 2;
                int cb_ry = db_list_hdr_y + db_list_hdr_h + row * db_row_h;
                int cb_pad_v = (db_row_h - cb_s) / 2;
                int cb_y = cb_ry + cb_pad_v;
                if (re && re->path &&
                    db_point_in(mx, my, cb_x, cb_y, cb_s, cb_s)) {
                    PL_ToggleSelection(re->path);
                    db_selected = idx;
                    db_detail_scroll = 0;
                    return true;
                }
                /* Favorite marker hit zone — `*` glyph between the
                 * checkbox and the filename text. Toggle on click. */
                int star_x = cb_x + cb_s + 2;
                int star_w = db_font_w;
                int star_y = cb_ry + 2;
                int star_h = db_row_h - 2;
                if (re && re->path &&
                    db_point_in(mx, my, star_x, star_y, star_w, star_h)) {
                    DBS_ToggleFavorite(re->path);
                    db_selected = idx;
                    /* If the active view is Favorites the row may
                     * have just disappeared.  Rebuild + restore by
                     * path so the selection follows the demo. */
                    char saved[MAX_OSPATH];
                    Q_strlcpy(saved, re->path, sizeof(saved));
                    db_rebuild_view();
                    db_restore_selected_path(saved);
                    return true;
                }
                if (idx == db_selected) {
                    /* Second click on the focused row plays it (demo
                     * leaves) — group rows are not playable, so
                     * `db_play_selected` is a no-op there. */
                    db_play_selected();
                } else {
                    db_selected = idx;
                    db_detail_scroll = 0;
                }
            }
            return true;
        }
        /* Detail-pane text selection start. Anchors the selection
         * at the clicked glyph; drag updates the focus via
         * DB_MouseEvent, Mouse1-up finalises via the common drag-
         * release handler. Checked after chip / splitter / list
         * hit tests so those UI controls keep priority. */
        if (cl_demo_browser_show_details &&
            cl_demo_browser_show_details->integer != 0 &&
            db_detail_w > 0 &&
            db_point_in(mx, my, db_detail_x, db_detail_y,
                        db_detail_w, db_detail_h)) {
            int frag, glyph;
            if (db_hit_frag(mx, my, &frag, &glyph)) {
                db_sel_anc_frag  = frag;  db_sel_anc_glyph = glyph;
                db_sel_foc_frag  = frag;  db_sel_foc_glyph = glyph;
                db_sel_active    = true;
                db_sel_has       = false;
            } else {
                db_clear_selection();
            }
            return true;
        }
        /* Header drag — only when fullscreen is off (dragging a
         * fullscreen window is a no-op anyway and it would churn the
         * geometry cvars for nothing). */
        if (!fs_on &&
            db_point_in(mx, my, db_win_x, db_win_y, db_win_w, db_header_h)) {
            db_dragging = true;
            db_drag_start_mx = mx;
            db_drag_start_my = my;
            db_drag_start_wx = db_win_x;
            db_drag_start_wy = db_win_y;
            return true;
        }
        return true;
    }
    default:
        /* While the overlay is visible, ALL keys are consumed —
         * otherwise in-demo playback lets letter presses fire
         * game binds (weapprev, "use Shotgun", etc.) and the
         * player-chat anti-spam yells at the user ("You can't
         * talk..."). Same contract the server browser enforces at
         * serverbrowser.c:2662 via its own `default: return true`.
         * Character input reaches the search / chip-filter buffers
         * through the separate DB_CharEvent path; DB_KeyEvent only
         * needs to fire on *special* keys (navigation, shortcuts)
         * and swallow the rest. */
        return true;
    }
}

bool DB_CharEvent(int ch)
{
    if (!db_visible) return false;
    if (ch < 32 || ch > 126) return false;

    /* Chip dropdown has priority when open: its own filter buffer
     * consumes typed characters so "map:q2dm" lands in the dropdown
     * filter and narrows the list. */
    if (db_dropdown_chip >= 0) {
        if (db_dropdown_filter_len + 1 >= (int)sizeof(db_dropdown_filter))
            return true;
        db_dropdown_filter[db_dropdown_filter_len++] = (char)ch;
        db_dropdown_filter[db_dropdown_filter_len]   = 0;
        db_dropdown_rebuild_filtered();
        return true;
    }

    /* Otherwise chars only edit the search buffer when the search
     * field is focused — matches server-browser behaviour. */
    if (!db_search_focused) return false;
    if (db_search_len + 1 >= DB_MAX_SEARCH - 1) return true;
    db_search_buf[db_search_len++] = (char)ch;
    db_search_buf[db_search_len] = 0;
    db_search_dirty = true;
    return true;
}

void DB_MouseEvent(int x, int y)
{
    db_mouse_px = x;
    db_mouse_py = y;

    if (!db_visible) return;

    /* In fullscreen, window-level drag (db_dragging) and window-
     * level resize (db_resizing) are intentionally disabled — the
     * click handler never sets those flags while fullscreen is on
     * (see the `!fs_on` guards at the header-drag and resize-grip
     * hit tests), so the window-geometry cvars are preserved and
     * a later `fullscreen 0` returns to the previous layout.
     *
     * Internal interactions — column splitter drag
     * (`db_col_resizing`), list / detail pane splitter drag
     * (`db_listpane_resizing`), selection drag (`db_sel_active`),
     * and scrollbar thumb drag (`db_scrollbar_dragging`) — are
     * fullscreen-agnostic: the layout they adjust is meaningful
     * in both modes.  The earlier blanket early-return here
     * silently blocked all of those in fullscreen. */

    int mx, my;
    db_get_hud_mouse(&mx, &my);

    if (db_dragging) {
        int dx = mx - db_drag_start_mx;
        int dy = my - db_drag_start_my;
        int nx = db_drag_start_wx + dx;
        int ny = db_drag_start_wy + dy;
        db_cvar_set_int(cl_demo_browser_x, nx);
        db_cvar_set_int(cl_demo_browser_y, ny);
    } else if (db_resizing) {
        int dw = mx - db_resize_start_mx;
        int dh = my - db_resize_start_my;
        int nw = db_resize_start_w + dw;
        int nh = db_resize_start_h + dh;
        if (nw < db_min_w) nw = db_min_w;
        if (nh < db_min_h) nh = db_min_h;
        db_cvar_set_int(cl_demo_browser_w, nw);
        db_cvar_set_int(cl_demo_browser_h, nh);
    } else if (db_col_resizing) {
        int i = db_col_resize_idx;
        if (i >= 0 && i + 1 < DB_SORT_COUNT) {
            int dx = mx - db_col_resize_start_mx;
            int nw_left  = db_col_resize_start_w_left  + dx;
            int nw_right = db_col_resize_start_w_right - dx;
            int col_min  = db_font_w * 4;
            if (nw_left  < col_min) { nw_right -= (col_min - nw_left);  nw_left = col_min; }
            if (nw_right < col_min) { nw_left  -= (col_min - nw_right); nw_right = col_min; }
            db_col_w_overrides[i]     = nw_left;
            db_col_w_overrides[i + 1] = nw_right;
        }
    } else if (db_listpane_resizing) {
        int dx = mx - db_listpane_resize_start_mx;
        db_list_w_override = db_listpane_resize_start_w + dx;
    } else if (db_sel_active) {
        /* Update selection focus as the user drags. Anchor stays
         * where Mouse1 first went down; focus follows the cursor
         * so the highlight rectangle grows or shrinks live. */
        int frag, glyph;
        if (db_hit_frag(mx, my, &frag, &glyph)) {
            db_sel_foc_frag  = frag;
            db_sel_foc_glyph = glyph;
        }
    } else if (db_scrollbar_dragging) {
        /* Drag the thumb: map pixel-y inside the track back to a
         * db_scroll row offset. db_scrollbar_drag_offset preserves
         * the click position inside the thumb so grabbing its
         * bottom doesn't jump the thumb up under the cursor. */
        int thumb_top   = my - db_scrollbar_drag_offset;
        int track_top   = db_scrollbar_y;
        int travel      = db_scrollbar_h - db_scrollbar_thumb_h;
        if (travel < 1) travel = 1;
        int clamped     = thumb_top - track_top;
        if (clamped < 0)      clamped = 0;
        if (clamped > travel) clamped = travel;
        int rows_visible = (db_list_h - db_list_hdr_h) / db_row_h;
        if (rows_visible < 1) rows_visible = 1;
        int scroll_range = db_max(0, db_view_row_count - rows_visible);
        db_scroll = (scroll_range * clamped) / travel;
        if (db_scroll < 0) db_scroll = 0;
        if (db_scroll > scroll_range) db_scroll = scroll_range;
    }
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void DB_Open_f(void)    { db_open();                             }
static void DB_Close_f(void)   { db_close();                            }
static void DB_Toggle_f(void)  { if (db_visible) db_close(); else db_open(); }

/* Opt-in native fixture/diagnostic. No work during normal browsing. */
static void DB_Fixture_f(void)
{
    const char *op = Cmd_Argv(1);
    DI_EnsureLoaded();
    if (!strcmp(op, "view")) {
        db_view_kind_t kind;
        if (db_view_from_name_or_legacy_int(Cmd_Argv(2), &kind)) db_set_view(kind);
    } else if (!strcmp(op, "search")) {
        Q_strlcpy(db_search_buf, Cmd_Argv(2), sizeof(db_search_buf));
        db_search_len = strlen(db_search_buf);
    } else if (!strcmp(op, "auto") || !strcmp(op, "refresh")) {
        // Exercise the actual Browser hit-test, without moving the OS pointer.
        int x = !strcmp(op, "auto") ? db_index_auto_x : db_index_refresh_x;
        int width = !strcmp(op, "auto") ? db_index_auto_w : db_index_refresh_w;
        db_mouse_px = (x + width / 2) * r_config.width / max(db_hud_scale_w, 1);
        db_mouse_py = (db_index_y + db_index_h / 2) * r_config.height / max(db_hud_scale_h, 1);
        bool handled = DB_KeyEvent(K_MOUSE1, true);
        DB_KeyEvent(K_MOUSE1, false);
        Com_Printf("DB_INDEX_CLICK %s handled=%d auto=%d busy=%d\n", op, handled,
                   db_index_autoscan->integer, DI_IsRebuilding());
        return;
    } else if (!strcmp(op, "hint")) {
        const di_entry_t *e = db_view_demo(atoi(Cmd_Argv(2)));
        if (e) {
            char text[4096];
            db_format_demo_hint(text, sizeof(text), e);
            Com_Printf("DB_HINT %s\n%s\n", e->path, text);
        }
        return;
    } else if (!strcmp(op, "hover")) {
        int index = atoi(Cmd_Argv(2));
        if (index >= 0 && index < db_view_row_count) {
            int x = db_columns[DB_SORT_FILENAME].x + db_checkbox_w + db_font_w + 12;
            int y = db_list_hdr_y + db_list_hdr_h + (index - db_scroll) * db_row_h + 4;
            // Internal overlay coordinates only; never warp the OS pointer.
            db_mouse_px = x * r_config.width / max(db_hud_scale_w, 1);
            db_mouse_py = y * r_config.height / max(db_hud_scale_h, 1);
        }
        return;
    } else if (!strcmp(op, "select")) {
        const di_entry_t *e = db_view_demo(atoi(Cmd_Argv(2)));
        if (e) PL_ToggleSelection(e->path);
        return;
    } else if (!strcmp(op, "queue")) {
        db_play_selected_queue();
        return;
    } else if (!strcmp(op, "play")) {
        db_selected = atoi(Cmd_Argv(2));
        db_play_selected();
        return;
    } else if (!strcmp(op, "hints")) {
        ui_hover_hint_t st = {0};
        unsigned d = (unsigned)(Q_clipf(Cvar_VariableValue("cl_q2prox_menu_hover_hint_delay"), .1f, 2.f) * 1000 + .5f);
        int failures = 0;
        failures += UI_HoverHintReady(&st, 1, 100, true);
        failures += UI_HoverHintReady(&st, 1, 100 + d - 1, true);
        failures += !UI_HoverHintReady(&st, 1, 100 + d, true);
        failures += !UI_HoverHintReady(&st, 2, 101 + d, true);
        failures += UI_HoverHintReady(&st, 0, 102 + d, true);
        failures += !UI_HoverHintReady(&st, 3, 301 + d, true);
        failures += UI_HoverHintReady(&st, 0, 302 + d, true);
        failures += UI_HoverHintReady(&st, 0, 803 + d, true);
        failures += UI_HoverHintReady(&st, 4, 804 + d, true);
        failures += UI_HoverHintReady(&st, 4, 9999, false);
        failures += st.active || st.key || st.grace_until;
        Com_Printf("DB_HINTS failures=%d\n", failures);
        return;
    }
    db_rebuild_filter();
    Com_Printf("DB_SNAPSHOT view=%s total=%d visible=%d busy=%d\n",
               db_view_name(db_view_kind), DI_EntryCount(), db_view_demo_count(), DI_IsRebuilding());
    for (int i = 0; i < db_view_row_count; i++) {
        const di_entry_t *e = db_view_demo(i);
        if (!e) continue;
        qhandle_t handle = 0;
        int64_t n = FS_OpenDemoPath(e->path, &handle, FS_MODE_READ);
        if (handle) FS_CloseFile(handle);
        Com_Printf("DB_ROW %d %s | %s | %s | bytes=%lld\n", i, e->path,
                   e->source_mod, e->mod, (long long)n);
    }
}

static const cmdreg_t db_cmds[] = {
    { "demo_browser_open",    DB_Open_f   },
    { "demo_browser_close",   DB_Close_f  },
    { "demo_browser_toggle",  DB_Toggle_f },
    { "demo_browser_fixture", DB_Fixture_f },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Init / shutdown                                                     */
/* ------------------------------------------------------------------ */

void DB_Init(void)
{
    db_index_autoscan = Cvar_FindVar("cl_demo_index_autoscan");
    cl_demo_browser_alpha = Cvar_Get("cl_demo_browser_alpha", "0.85",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_scale = Cvar_Get("cl_demo_browser_scale", "1.5",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_x = Cvar_Get("cl_demo_browser_x", "-2147483648",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_y = Cvar_Get("cl_demo_browser_y", "-2147483648",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_w = Cvar_Get("cl_demo_browser_w", "0",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_h = Cvar_Get("cl_demo_browser_h", "0",
                                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_show_details = Cvar_Get("cl_demo_browser_show_details", "1",
                                            CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_row_colors = Cvar_Get("cl_demo_browser_row_colors", "1",
                                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_pillarbox_workspace =
        Cvar_Get("cl_demo_browser_pillarbox_workspace", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_show_broken = Cvar_Get("cl_demo_browser_show_broken", "1",
                                           CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_show_packed = Cvar_Get("cl_demo_browser_show_packed", "0",
                                           CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_fullscreen = Cvar_Get("cl_demo_browser_fullscreen", "0",
                                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_demo_browser_remember_tab = Cvar_Get("cl_demo_browser_remember_tab", "1",
                                            CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-04-26: storage form is the stable string name
     * ("all", "favorites", "date", "mod", "map", "pov") rather than
     * an integer enum value, so future enum reordering doesn't make
     * existing configs jump to the wrong tab on next launch.
     * Legacy integer values (0..DB_VIEW_COUNT-1) are accepted on
     * read for backward compatibility — db_view_from_name_or_legacy_int
     * folds them into the matching kind, and the next db_set_view
     * rewrites the cvar in the new form. */
    cl_demo_browser_last_tab = Cvar_Get("cl_demo_browser_last_tab", "all",
                                        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_Register(db_cmds);

    /* Sidecar user-state (favorites and future recent/resume slots). */
    DBS_Init();
}

void DB_Shutdown(void)
{
    DBS_Shutdown();
    Cmd_Deregister(db_cmds);
    Z_Free(db_filter);
    db_filter = NULL;
    db_filter_cap = 0;
    db_filter_count = 0;
    db_visible = false;
}
