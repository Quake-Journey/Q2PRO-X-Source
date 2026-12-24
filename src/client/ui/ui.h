/*
Copyright (C) 1997-2001 Id Software, Inc.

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

#pragma once

#include "shared/shared.h"
#include "shared/list.h"
#include "common/cmd.h"
#include "common/common.h"
#include "common/cvar.h"
#include "../avfx.h"
#include "common/field.h"
#include "common/zone.h"
#include "client/keys.h"
#include "client/sound/sound.h"
#include "client/client.h"
#include "client/ui.h"
#include "refresh/refresh.h"
#include "menu_font.h"

#define UI_Malloc(s)        Z_TagMalloc(s, TAG_UI)
#define UI_Mallocz(s)       Z_TagMallocz(s, TAG_UI)
#define UI_CopyString(s)    Z_TagCopyString(s, TAG_UI)

#define MIN_MENU_ITEMS  64
#define MAX_MENU_ITEMS  250000000

typedef enum {
    MTYPE_BAD,
    MTYPE_SLIDER,
    MTYPE_LIST,
    MTYPE_ACTION,
    MTYPE_SPINCONTROL,
    MTYPE_SEPARATOR,
    MTYPE_FIELD,
    MTYPE_BITFIELD,
    MTYPE_PAIRS,
    MTYPE_STRINGS,
    MTYPE_VALUES,
    MTYPE_TOGGLE,
    MTYPE_STATIC,
    MTYPE_KEYBIND,
    MTYPE_BITMAP,
    MTYPE_SAVEGAME,
    MTYPE_LOADGAME
} menuType_t;

#define QMF_LEFT_JUSTIFY    BIT(0)
#define QMF_GRAYED          BIT(1)
#define QMF_NUMBERSONLY     BIT(2)
#define QMF_HASFOCUS        BIT(3)
#define QMF_HIDDEN          BIT(4)
#define QMF_DISABLED        BIT(5)
#define QMF_CUSTOM_COLOR    BIT(6)
#define QMF_LIVEUPDATE      BIT(7)
// Guided/standalone-menu Q2PRO-X feature badge. Set per-item via the
// menu-script `--q2prox` flag. The draw layer renders a small green
// "(X)" marker after the label but ONLY when the active UI was loaded
// from q2pro-x.menu2 (uis.guided_mode_active). The emergency classic
// fallback ignores this flag completely.
#define QMF_Q2PROX_BADGE    BIT(8)
// Q2PRO-X: decorative non-selectable section header.  Used by script
// keyword `section` and rendered with stronger contrast than a plain
// `blank "label"` separator.
#define QMF_SECTION_HEADER  BIT(9)
// Q2PRO-X: editable AVFX custom-preset title.  Drawn like a section
// header, but backed by cl_avfx_user_preset_name_N and persisted into
// the matching v_p_user_N.cfg when committed.
#define QMF_AVFX_CUSTOM_PRESET_NAME BIT(10)
// Q2PRO-X: row is meaningful only when the local Q2PRO-X game DLL is
// active. The menu runtime maps this to QMF_HIDDEN while the marker
// cvar says a stock/foreign game DLL is running.
#define QMF_Q2PROX_GAME_ONLY BIT(11)
// Script-defined stronger text weight (`--bold`). The current menu atlas is
// already bold; a second one-pixel-offset pass provides a deliberate emphasis
// for warnings, commands and editable preset headings without a second atlas.
#define QMF_BOLD             BIT(12)
// Q2PRO-X: the editable AVFX custom-preset title belongs to the global
// baseq2-backed slot set.  Without this flag it belongs to the legacy
// mod-dependent current-gamedir set.
#define QMF_AVFX_CUSTOM_PRESET_GLOBAL BIT(13)
// Q2PRO-X: custom-preset title belongs to one of the two six-slot musical
// categories.  Combined with GLOBAL for the baseq2-backed global set.
#define QMF_AVFX_CUSTOM_PRESET_MUSICAL BIT(14)
// Q2PRO-X 1.6: the editable title belongs to the PLAYER CONTACT preset domain,
// which is disjoint from the ordinary AVFX preset domain in both directions.
// Combined with GLOBAL because all twelve contact slots are real baseq2 files.
#define QMF_AVFX_CONTACT_PRESET_NAME BIT(15)
#define QMF_LIGHTING_PRESET_NAME BIT(16)
#define QMF_VISIBILITY_PRESET_NAME BIT(17)
/* Personal text fields use the existing CP1251-capable edit font. */
#define QMF_CYRILLIC_FIELD BIT(18)
#define QMF_EXPLANATION BIT(19)
/* `--refresh` on a live value row: a change re-reads every row of the menu
 * stack from its cvar (one row can write others, e.g. a palette picks RGB). */
#define QMF_REFRESH_ON_CHANGE BIT(20)
/* HF1 round 9 (Codex r11 review section 3): `--refresh-page` on a live value
 * row: a change re-reads the rows of the row's OWN page only, at once (the
 * row's setting handler has already applied its effect).  Other open pages
 * keep their unapplied values; `--refresh` keeps its whole-stack meaning. */
#define QMF_REFRESH_PAGE_ON_CHANGE BIT(21)
/* Separate from script/show-if state: capability changes cannot clear it. */
#define QMF_SOUND_UNAVAILABLE BIT(22)
#define QMF_AVFX_ESPORTS_LINK BIT(23)
#define QMF_INACTIVE (QMF_GRAYED | QMF_SOUND_UNAVAILABLE)

typedef enum {
    QMS_NOTHANDLED,
    QMS_SILENT,
    QMS_IN,
    QMS_MOVE,
    QMS_OUT,
    QMS_BEEP
} menuSound_t;

#define RCOLUMN_OFFSET  (CONCHAR_WIDTH * 2)
#define LCOLUMN_OFFSET -RCOLUMN_OFFSET

#define GENERIC_SPACING(x)   ((x) + (x) / 4)

#define MENU_SPACING    GENERIC_SPACING(CONCHAR_HEIGHT)

#define DOUBLE_CLICK_DELAY    300

#define UI_IsItemSelectable(item) \
    ((item)->type != MTYPE_SEPARATOR && \
     (item)->type != MTYPE_STATIC && \
     !((item)->flags & (QMF_INACTIVE | QMF_HIDDEN | QMF_DISABLED)))

typedef struct menuFrameWork_s {
    list_t  entry;

    char    *name, *title, *status;
    /* Q2PRO-X 2026-04-26: Russian title localization. Populated by
     * parser `title-ru` token, by sidecar `localize`/`title-ru`, or
     * set directly by C-built menus. Resolved at draw time via
     * Menu_ResolveTitle(); NULL = no RU translation, falls back to
     * English `title`. */
    char    *title_ru;

    void    **items;
    int     nitems;

    bool compact;
    bool personal_style;
    bool transparent;
    bool book_page; // ordinary navigable page with a custom draw callback
    bool inherit_parent_scale; // modal fits itself; retain the underlying page's scale
    bool keywait;

    qhandle_t image;
    color_t color;
    int y1, y2;

    int mins[2];
    int maxs[2];

    qhandle_t banner;
    vrect_t banner_rc;

    qhandle_t plaque;
    vrect_t plaque_rc;

    qhandle_t logo;
    vrect_t logo_rc;

    bool (*push)(struct menuFrameWork_s *);
    void (*pop)(struct menuFrameWork_s *);
    void (*expose)(struct menuFrameWork_s *);
    void (*draw)(struct menuFrameWork_s *);
    void (*size)(struct menuFrameWork_s *);
    void (*free)(struct menuFrameWork_s *);
    menuSound_t (*keydown)(struct menuFrameWork_s *, int);
} menuFrameWork_t;

typedef struct menuCommon_s {
    menuType_t type;
    int id;
    char *name;
    /* Q2PRO-X 2026-04-26: Russian item-label localization. Populated
     * by parser `--name-ru` / `-N`, by sidecar `localize`/`item-ru`,
     * or set directly by C-built menus. Resolved at draw / init time
     * via Menu_ResolveName(); NULL = no RU translation, fallback to
     * English `name`. */
    char *name_ru;
    menuFrameWork_t *parent;
    /* HF1 round 10: for a `--refresh-page` row only - the page of the menu
     * file it was written on.  A copy of the row on another page (a personal
     * menu: memcpy keeps this, Menu_AddItem resets `parent`) knows its home. */
    menuFrameWork_t *refresh_home;
    color_t color;
    vrect_t rect;
    char *status;
    // Q2PRO-X Russian display-localization baseline: optional Russian
    // translation of `status`. Populated by menu parser's `--status-ru`
    // (script.c) or set directly by C-built menus. Menu_ResolveStatus()
    // picks between the two based on CL_RussianDisplayEnabled() at draw
    // time; NULL here = no RU translation for this row, falls back to
    // English `status`.
    char *status_ru;

    int x, y;
    int width, height;

    int flags;
    int uiFlags;

    menuSound_t (*activate)(struct menuCommon_s *);
    menuSound_t (*change)(struct menuCommon_s *);
    menuSound_t (*keydown)(struct menuCommon_s *, int key);
    menuSound_t (*focus)(struct menuCommon_s *, bool gain);
    /* Q2PRO-X: `--show-if "<cvar> <v> [v ...]"` (script.c apply_show_if).
     * menu.c hides the row while the cvar holds none of the listed integer
     * values (0..31); the row keeps its value meanwhile. */
    cvar_t *show_if_cvar;
    unsigned show_if_mask;
    /* `--show-if "~<cvar> <v> ..."`: the row stays visible but greyed (not
     * selectable) while the cvar holds none of the values (HF1). */
    bool show_if_grey;
} menuCommon_t;

typedef struct {
    menuCommon_t generic;
    inputField_t field;
    cvar_t *cvar;
    int width;
    char originalText[MAX_FIELD_TEXT];
    unsigned clickTime;
    bool editing;
} menuField_t;

#define SLIDER_RANGE 10

typedef struct {
    menuCommon_t generic;
    cvar_t *cvar;
    bool modified;

    float minvalue;
    float maxvalue;
    float curvalue;
    float step;

    // Value label (shown to the right of the slider bar).
    char *valuefmt;         // optional printf format (e.g. "%d%%"), NULL = auto
    int   valueprecision;   // decimal places for auto format (-1 = auto-detect)
    float displayscale;     // shown value = cvar value * this (0 = 1), e.g. 100 for 0..2 as %
    bool  hidevalue;        // suppress value label
    char *zerolabel;        // optional value text at 0, e.g. "Off" (--zero-label)
    char *zerolabel_ru;     // its Russian text (--zero-label-ru)
} menuSlider_t;

#define MAX_COLUMNS     8

#define MLIST_SPACING           GENERIC_SPACING(CONCHAR_HEIGHT)
#define MLIST_BORDER_WIDTH      1
#define MLIST_SCROLLBAR_WIDTH   GENERIC_SPACING(CONCHAR_WIDTH)
#define MLIST_PRESTEP           3
#define MLIST_PADDING           (MLIST_PRESTEP*2)

#define MLF_HEADER      BIT(0)
#define MLF_SCROLLBAR   BIT(1)
#define MLF_COLOR       BIT(2)

typedef struct {
    const char *name;
    int width;
    int uiFlags;
} menuListColumn_t;

typedef struct menuList_s {
    menuCommon_t generic;

    void        **items;
    int         numItems;
    int         maxItems;
    int         mlFlags;
    int         extrasize;

    int         prestep;
    int         curvalue;
    unsigned    clickTime;

#if 0
    char        scratch[8];
    int         scratchCount;
    unsigned    scratchTime;
#endif

    int     drag_y;

    menuListColumn_t    columns[MAX_COLUMNS];
    int                 numcolumns;
    int                 sortdir, sortcol;

    menuSound_t (*sort)(struct menuList_s *);
} menuList_t;

typedef struct {
    menuCommon_t generic;
    cvar_t *cvar;

    char    **itemnames;
    /* Q2PRO-X 2026-04-26: Russian display labels for spin/pairs/values.
     * Same length as `itemnames` when set; resolved per-index via
     * Spin_ResolveItemName(). NULL pointer or NULL slot = use English. */
    char    **itemnames_ru;
    char    **itemvalues;
    int     numItems;
    int     curvalue;

    int         mask;
    bool        negate;
    bool color_palette;
} menuSpinControl_t;

typedef enum {
    ACTION_CHOICE_NONE, ACTION_CHOICE_TOGGLE, ACTION_CHOICE_COLOR,
    ACTION_CHOICE_INHERIT_COLOR, ACTION_CHOICE_MODEL_COLOR
} menuActionChoice_t;

typedef struct menuAction_s {
    menuCommon_t generic;
    char *cmd;
    menuActionChoice_t choice;
    const char *toggle_cvar;
    void (*refresh_choice)(struct menuAction_s *);
    bool refresh;   // resync menu values from cvars after activation
    /* Optional live label (font picker). Return false for normal label draw. */
    bool (*draw_label)(menuCommon_t *, int x, int y, int flags);
} menuAction_t;

typedef struct {
    menuCommon_t generic;
} menuSeparator_t;

typedef struct {
    menuCommon_t    generic;
    int             maxChars;
} menuStatic_t;

typedef struct {
    menuCommon_t generic;
    qhandle_t pics[2];
    char *cmd;
} menuBitmap_t;

typedef struct {
    menuCommon_t    generic;
    char            binding[32];
    char            altbinding[32];
    char            *cmd;
    /* Non-NULL turns this row into a cvar-backed key chord instead of an
     * ordinary one-key Quake bind. */
    cvar_t          *chord_cvar;
    char            *altstatus;
    /* Q2PRO-X: optional Russian translation of `altstatus`, shown
     * during the keybind capture prompt when CL_RussianDisplayEnabled()
     * is true. NULL = English-only, falls back to `altstatus`. */
    char            *altstatus_ru;
} menuKeybind_t;

#define MAX_PLAYERMODELS 1024

typedef struct {
    int nskins;
    char **skindisplaynames;
    char *directory;
} playerModelInfo_t;

void PlayerModel_Load(void);
void PlayerModel_Free(void);

#define MAX_MENU_DEPTH    16

// animated menu cursor
#define CURSOR_WIDTH    32
#define CURSOR_OFFSET   25

#define NUM_CURSOR_FRAMES 15

typedef struct {
    bool initialized;
    unsigned realtime;
    int width, height; // scaled
    float scale;
    int menuDepth;
    menuFrameWork_t *layers[MAX_MENU_DEPTH];
    menuFrameWork_t *activeMenu;
    menuCommon_t *mouseTracker;
    int mouseCoords[2];
    bool mouseInside;       // Q2PRO-X: false when last mouse position was in
                            // pillarbox black bars (outside content rect).
                            // Click events on K_MOUSE* are swallowed in
                            // UI_KeyEvent when this is false; drag continues
                            // unaffected because release is always processed.
    bool entersound;        // play after drawing a frame, so caching
                            // won't disrupt the sound
    bool transparent;
    bool pendingRefresh;    // resync active menu values from cvars next frame
    int numPlayerModels;
    playerModelInfo_t pmi[MAX_PLAYERMODELS];
    char weaponModel[32];

    qhandle_t backgroundHandle;
    qhandle_t fontHandle;
    // Q2PRO-X Russian display-localization baseline: supplementary
    // Cyrillic atlas (q2prox_console_font) that UI_DrawString routes
    // non-ASCII bytes to when CL_RussianDisplayEnabled() is true. The
    // stock fontHandle (conchars) keeps rendering ASCII 1:1 so menu
    // text that doesn't carry Cyrillic looks identical to pre-branch.
    // Lazy-loaded on first draw that needs it; cleared and retried in
    // UI_Init so vid_restart reloads the handle cleanly.
    qhandle_t fontHandleRu;
    bool      fontHandleRuTried;
    // Browser-style unified CP1251 atlas used by editable menu fields
    // whose backing storage is inputField_t/CP1251.
    qhandle_t fieldFontHandle;
    bool      fieldFontHandleTried;
    qhandle_t cursorHandle;
    int cursorWidth, cursorHeight;

    qhandle_t bitmapCursors[NUM_CURSOR_FRAMES];

    // Q2PRO-X guided/standalone menu state. Q2PRO-X 1.4 forces guided
    // (cl_q2prox_menu_mode is deprecated/ignored; -q2proxmenu2 is a
    // no-op). Set to true by UI_LoadScript_Guided() when the standalone
    // q2pro-x.menu2 was loaded successfully; false only on the emergency
    // classic fallback path. Read by the draw layer to gate the green
    // "(X)" Q2PRO-X feature badge so it never appears in the classic
    // fallback.
    bool guided_mode_active;

    struct {
        color_t background;
        color_t normal;
        color_t active;
        color_t selection;
        color_t disabled;
    } color;
} uiStatic_t;

extern uiStatic_t   uis;

extern list_t       ui_menus;

extern cvar_t       *ui_debug;

void        UI_PushMenu(menuFrameWork_t *menu);
void        UI_ForceMenuOff(void);
void        UI_PopMenu(void);
void        UI_SetCloseReturnCommand(const char *cmd);
void        UI_ClearCloseReturnCommand(void);
void        UI_StartSound(menuSound_t sound);
bool        UI_DoHitTest(void);
bool        UI_CursorInRect(const vrect_t *rect);
void        *UI_FormatColumns(int extrasize, ...) q_sentinel;
char        *UI_GetColumn(char *s, int n);
void        UI_DrawString(int x, int y, int flags, const char *string);
void        UI_DrawChar(int x, int y, int flags, int ch);
// Display-cell count of a UTF-8 string (each ASCII byte = 1 cell, each
// valid UTF-8 sequence = 1 cell regardless of source byte length).
// Drives correct CENTER/RIGHT alignment and word-wrap in the bottom
// status bar for Russian text.
int         UI_Utf8Cells(const char *string);
void        UI_DrawRect8(const vrect_t *rect, int border, int c);
//void        UI_DrawRect32(const vrect_t *rect, int border, uint32_t color);
void        UI_StringDimensions(vrect_t *rc, int flags, const char *string);

void        UI_LoadScript(void);
menuFrameWork_t *UI_FindMenu(const char *name);

void        Menu_Init(menuFrameWork_t *menu);
void        Menu_RefreshFontValues(menuFrameWork_t *menu);
void        Menu_Size(menuFrameWork_t *menu);
/* Shared menu/overlay hover hints: identical delay, 500 ms grace,
 * hide/transition policy, wrapping, font and opacity settings. State is per owner. */
typedef struct {
    uintptr_t key;
    unsigned since, grace_until;
    bool active;
} ui_hover_hint_t;
bool UI_HoverHintReady(ui_hover_hint_t *state, uintptr_t key, unsigned now, bool enabled);
void UI_DrawHoverHint(ui_hover_hint_t *state, uintptr_t key, const char *text,
                       int width, int height, int mouse_x, int mouse_y, unsigned now);

void        Menu_Draw(menuFrameWork_t *menu);
bool        Menu_AlphaPanelOnly(void);
int         Menu_StatusHeightForWidth(const menuFrameWork_t *menu, int width);
int         Menu_LogoPreviewReserve(const menuFrameWork_t *menu);
/* Q2PRO-X 2026-04-28: visible content bounds for modern visual
 * layer.  Walks every non-hidden item; uses item->y + row height
 * for vertical, item->rect (or computed text-width for labelled
 * separators) for horizontal.  Falls back to centered 70%-of-width
 * when no item supplies an x-rect.  Returns false on empty menus. */
bool        Menu_GetModernContentBounds(const menuFrameWork_t *menu,
                                        int *out_x0, int *out_y0,
                                        int *out_x1, int *out_y1);
/* Q2PRO-X 2026-04-28 review tail: drop the cached q2prox_menu_logo
 * refresh handle so the next main-menu draw re-registers against
 * the freshly-rebuilt image table.  Must be called from UI_Init
 * (and any other refresh-restart entry point). */
void        MenuModern_VidRestart(void);
/* Q2PRO-X 2026-04-26: locale-aware accessors for menu chrome.
 * Each prefers the *_ru field when CL_MenuRussianDisplayEnabled()
 * is true and the field is set. NULL-safe. Use these instead of
 * touching `menu->title` / `item->name` / `s->itemnames[i]`
 * directly in any draw / init / width-measure path. */
const char *Menu_ResolveTitle(const menuFrameWork_t *menu);
const char *Menu_ResolveName(const menuCommon_t *item);
const char *Spin_ResolveItemName(const menuSpinControl_t *s, int idx);
void        Menu_AddItem(menuFrameWork_t *menu, void *item);
menuSound_t Menu_SelectItem(menuFrameWork_t *menu);
menuSound_t Menu_SlideItem(menuFrameWork_t *menu, int dir);
menuSound_t Menu_KeyEvent(menuCommon_t *item, int key);
menuSound_t Menu_CharEvent(menuCommon_t *item, int key);
menuSound_t Menu_TextEvent(menuCommon_t *item, const char *utf8);
menuSound_t Menu_MouseMove(menuCommon_t *item);
menuSound_t Menu_Keydown(menuFrameWork_t *menu, int key);
void        Menu_SetFocus(menuCommon_t *item);
bool        Menu_UpdateVisibility(menuFrameWork_t *menu);
menuSound_t     Menu_AdjustCursor(menuFrameWork_t *menu, int dir);
menuCommon_t    *Menu_ItemAtCursor(menuFrameWork_t *menu);
menuCommon_t    *Menu_HitTest(menuFrameWork_t *menu);
const char *Menu_ItemHint(const menuCommon_t *item);
void        MenuList_Init(menuList_t *l);
void        MenuList_SetValue(menuList_t *l, int value);
void        MenuList_Sort(menuList_t *l, int offset,
                          int (*cmpfunc)(const void *, const void *));
void SpinControl_Init(menuSpinControl_t *s);
bool Menu_HasChoices(menuCommon_t *item);
void UI_CycleColorChoice(menuAction_t *action,int direction);
menuSound_t Menu_SetChoiceValue(menuSpinControl_t *s, int index);
void UI_ChoiceReset(void);
void UI_ChoiceTick(void);
bool UI_ChoiceStart(int key);
bool UI_ChoiceKey(int key, bool down);
bool UI_ChoiceMouse(void);
bool UI_ChoiceOpen(void);
void UI_ChoiceDraw(void);
void UI_ChoiceInfo(void);
bool        Menu_Push(menuFrameWork_t *menu);
void        Menu_Pop(menuFrameWork_t *menu);
void        Menu_Free(menuFrameWork_t *menu);
void        Menu_RefreshValues(menuFrameWork_t *menu);
void        Menu_RefreshLiveValues(menuFrameWork_t *menu);

void M_Menu_PlayerConfig(void);
void M_Menu_Demos(void);
void M_Menu_Servers(void);
void M_Menu_Mods(void);
// OpenTDM-X pages built from the installed bot package (otx_menu.c)
void UI_OTXInit(void);
void UI_OTXShutdown(void);
void M_Menu_CoveringsPicker(void);
void M_Menu_VoiceMicPick(void);
void M_Menu_FontPickers(void);
void M_Menu_SoundDriver(void);   // HF1: sound driver and device page
void M_Menu_VisPlayerModelColors(void);
void M_Menu_PlayerAppearance(void);
bool Menu_Q2ProxGameDllActive(void);
void UI_PersonalMenusInit(void);
/* HF1 round 10: a personal control was re-read from its setting (a profile
 * copy changed it): its "before" snapshot follows, so leaving the page does
 * not count it as the player's change. */
void UI_PersonalRowReread(menuCommon_t *it);
void UI_PersonalMenusShutdown(void);
void UI_PersonalBeforePush(void);
bool UI_PersonalRefreshMode(void);
const char *UI_PersonalHoverHelp(menuFrameWork_t *menu);
menuCommon_t *UI_PersonalHoverItem(menuFrameWork_t *menu);
void UI_PersonalAfterPop(void);
void UI_PersonalDrawAdd(menuFrameWork_t *menu);
void UI_PersonalCompose(menuFrameWork_t *menu);
bool Menu_PanelRect(const menuFrameWork_t *menu, vrect_t *rect);
float UI_MenuAlpha(void);
const char *UI_MenuLinkTarget(menuCommon_t *item);
const cvar_t *UI_ItemBoundCvar(const menuCommon_t *it);
typedef struct { int page, subject, part, row, param_key; unsigned revision; } ui_search_location_t;
typedef void (*ui_search_open_t)(ui_search_location_t where, const char *name);
void UI_SearchCatalogRow(const char *section, const char *en, const char *ru, const char *key,
                         ui_search_location_t where, ui_search_open_t open);
void UI_PersonalSearchCatalog(void);
void UI_PersonalFitSearch(menuFrameWork_t *menu, vrect_t *field);
void UI_OTXSearchCatalog(void);
void UI_MenuSearchInit(void);
menuCommon_t *UI_FindSettingItem(const char *name);
void UI_PushMenuPath(menuFrameWork_t *menu, const char *setting);
bool UI_IsMenuPage(const menuFrameWork_t *menu);
bool UI_MenuBookDrawerAtCursor(void);
bool UI_MenuSearchEnabled(const menuFrameWork_t *menu);
int UI_MenuSearchHeader(const menuFrameWork_t *menu);
int UI_MenuSearchTop(const menuFrameWork_t *menu, int first_row);
void UI_MenuBookReserveHeader(int height);
void UI_MenuSearchReset(void);
void UI_MenuSearchDraw(void);
void UI_MenuSearchMouse(void);
bool UI_MenuSearchKey(int key);
bool UI_MenuSearchText(const char *utf8);
void UI_MenuSearchInfo(void);
void UI_MenuBookInit(void);
void UI_MenuBookChanged(bool back);
int UI_MenuBookRailBudget(void);
int UI_MenuBookLayoutKey(void);
void UI_MenuBookCanvas(int width, int height);
vrect_t UI_MenuBookViewport(void);
vrect_t UI_MenuBookArea(int width, int height, float scale);
void UI_MenuBookDraw(void);
void UI_MenuBookBeginFrame(void);
void UI_MenuBookCapturePage(menuFrameWork_t *menu);
void UI_MenuBookReset(void);
bool UI_MenuBookTabFocus(void);
bool UI_MenuBookFixed(void);
void UI_MenuBookInfo(void);
menuCommon_t *UI_BookSelectedLink(int level);
int UI_BookObstacles(vrect_t out[4]);
const char *UI_ScriptMenuTarget(const menuCommon_t *item);
void UI_BookClickTab(int index);
bool UI_SearchObstacle(vrect_t *rect);
bool Menu_LogoObstacle(menuFrameWork_t *menu, vrect_t *rect);
void Q2PX_MusicButtons_ExtendBounds(vrect_t *rect);
void UI_BookDrawButton(vrect_t r, const char *name, bool selected, bool hot, float text_scale);
int UI_FavoritesFooter(void);
void UI_FavoritesInit(void);
void UI_FavoritesCancel(void);
bool UI_FavoritesStartTab(int index, int level, menuCommon_t *item);
bool UI_FavoritesKey(int key, bool down);
bool UI_FavoritesMouse(void);
bool UI_FavoritesOwnInput(void);
void UI_FavoritesDraw(void);
void UI_VisualInit(void);
void UI_WeatherInit(void);
unsigned UI_DrawHolidayScene(menu_weather_t scene, int w, int h, float seconds, float opacity,
                             qhandle_t fx, qhandle_t actors);
void UI_WeatherFreeScenery(void);
bool UI_WeatherBackdrop(void);
bool UI_WeatherSeeThrough(void);
void UI_WeatherPanelLight(int x,int y,int w,int h);
void UI_VisualPage(menuFrameWork_t *menu);
bool UI_VisualKey(int key, bool down);
void UI_VisualMouse(void);
void UI_VisualDraw(void);
void UI_VisualPick_f(void);
void UI_VisualCompare_f(void);
void UI_VisualInfo(void);
/* Resolve the visible source in this frame's UI coordinates after layout. */
typedef vrect_t (*ui_trace_source_t)(void);
void UI_TraceStart(ui_trace_source_t source, menuCommon_t *row);
void UI_TraceMenuLink(menuCommon_t *item);
void UI_TraceLink(ui_trace_source_t source, const char *target);
bool UI_TraceActive(void);
void UI_TraceDraw(const vrect_t *obstacles, int count);
void UI_FavoriteGuides(vrect_t moving, const vrect_t *boxes, int count, int skip);
void UI_FavoritesInfo(void);
const char *UI_OTXBookTarget(menuCommon_t *item);
const char *UI_CoveringsBookTarget(const menuCommon_t *item);
bool UI_OTXBookMatches(menuCommon_t *item, const menuFrameWork_t *next);
bool UI_OTXBookOpenTable(menuCommon_t *item);
bool UI_MenuBookKey(int key);
const char *UI_PersonalMenuLink(const menuCommon_t *item);
bool UI_PersonalAddKey(menuFrameWork_t *menu, int key);
/* Q2PRO-X 1.5 mod-config presets: root, three target pages, a slot page and
 * one compact modal.  Every label comes from the live catalog. */
void M_Menu_ModCfgPresets(void);
void M_Menu_DemoAnalyticsColors(void);
void M_Menu_DemoItemTimerColors(void);

// Q2PRO-X AVFX custom-preset overwrite-confirmation modal
// (src/client/ui/avfx_preset_confirm.c). PresetConfirm_Init registers the
// `ui_avfx_save_custom` command and is called from UI_Init; the request
// entry is invoked by that command (and may be called directly).
void UI_AVFX_PresetConfirm_Init(void);

// Q2PRO-X 1.5 Network God first-use Automatic permission modal
// (src/client/ui/network_god_confirm.c).  Init registers the
// `ui_network_god_auto_confirm` command from UI_Init; the request entry, which
// the client owner calls when Automatic is selected without a confirmation,
// is public in inc/client/ui.h.
void UI_NetworkGod_Confirm_Init(void);
/* MAPGEN-1: the generator's modal notice. */
void UI_MapGen_NoticeInit(void);
void UI_AVFX_RequestCustomPresetSaveScoped(bool global_scope, int slot);
void UI_AVFX_RequestCustomPresetSave(int slot);
void UI_AVFX_RequestCustomPresetLoadScoped(avfx_custom_preset_scope_t scope,
                                           int slot);
void UI_AVFX_RequestCustomPresetSaveCategory(avfx_custom_preset_scope_t scope,
                                             int slot);
bool UI_AVFX_TryCommitCustomPresetRename(avfx_custom_preset_scope_t scope,
                                         int slot, const char *name);
bool UI_AVFX_BeginCustomPresetRenameCategory(avfx_custom_preset_scope_t scope,
                                             int slot);
bool UI_AVFX_BeginContactPresetRename(int slot);
bool UI_Lighting_BeginPresetRename(int slot);
bool UI_Lighting_TryCommitPresetRename(int slot, const char *name);
bool UI_Visibility_BeginPresetRename(int slot);
bool UI_Visibility_TryCommitPresetRename(int slot, const char *name);
bool UI_AVFX_BeginCustomPresetRenameScoped(bool global_scope, int slot);
bool UI_AVFX_BeginCustomPresetRename(int slot);

void UI_DrawStyledMenuText(int x,int y,int flags,const char *text,float scale);
void UI_DrawMenuFocusBox(int x,int y,int w,int h,int text_x,int text_w,int opacity);

qhandle_t UI_LegacyRussianFont(void);
