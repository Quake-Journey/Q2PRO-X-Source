#include "ui.h"
#include "system/system.h"
#include "../menu_colors.h"

#define BOOK_MARGIN 6
#define BOOK_INDENT 7
#define BOOK_SIDE_GAP 14

typedef struct {
    int level;
    menuCommon_t *item;
    const char *target;
    bool active;
} book_tab_t;

typedef struct {
    book_tab_t *tabs;
    int count, active, row_height, rows;
    vrect_t page, rail, toggle;
    int side, stride, columns, bands, scroll_limit;
    vrect_t prev, next;
    float dock_scale, ratio;
    int mouse_x, mouse_y;
    bool horizontal, left, compact;
} book_layout_t;

static book_tab_t *tab_buffer;
static int tab_capacity;
static cvar_t *book_layout;
static cvar_t *book_effect;
static cvar_t *book_fixed, *book_center;
static struct {
    unsigned start, last_scroll;
    float scroll, goal;
    int cursor, layout_key;
    bool centering;
    bool transitioning, back, drawer, reveal_active, focus;
} book;
static vrect_t canvas, saved_viewport, active_tab_face;
static bool viewport_changed;

void UI_MenuBookInit(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    book_layout = Cvar_Get("cl_menu_book_layout", "0", flags);
    book_effect = Cvar_Get("cl_menu_book_effect", "1", flags);
    book_fixed = Cvar_Get("cl_menu_book_fixed", "0", flags);
    book_center = Cvar_Get("cl_menu_book_center", "0", flags);
}

void UI_MenuBookReset(void)
{
    Z_Free(tab_buffer);
    tab_buffer = NULL;
    tab_capacity = 0;
    memset(&book, 0, sizeof(book));
    memset(&canvas, 0, sizeof(canvas));
    R_BookReset();
}

static int Book_Side(void)
{
    return book_layout ? Q_clip(book_layout->integer, 0, 4) : 0;
}

bool UI_IsMenuPage(const menuFrameWork_t *page)
{
    return page && !page->inherit_parent_scale &&
           (!page->draw || page->draw == Menu_Draw || page->book_page);
}

static bool Book_PageEnabled(void)
{
    return Book_Side() && uis.menuDepth && UI_IsMenuPage(uis.layers[uis.menuDepth - 1]);
}

static bool Book_Enabled(void)
{
    if (!Book_PageEnabled()) return false;
    const char *name = uis.layers[uis.menuDepth - 1]->name;
    return !name || (strcmp(name, "main") && strcmp(name, "game"));
}

bool UI_MenuBookFixed(void)
{
    return Book_Enabled() && book_fixed->integer;
}

bool UI_MenuBookTabFocus(void)
{
    return book.focus && Book_Enabled() && !uis.activeMenu->keywait;
}

void UI_MenuBookChanged(bool back)
{
    book.start = Sys_Milliseconds();
    book.transitioning = true;
    book.back = back;
    book.drawer = book.focus;
    book.reveal_active = true;
    R_BookFreeze();
}

int UI_MenuBookRailBudget(void)
{
    return Book_Enabled() && Book_Side() <= 2 && !UI_MenuBookFixed() ?
        max(136, Q_rint(145 * MenuColors_Size(MENU_SIZE_ITEM))) + 30 + BOOK_SIDE_GAP : 0;
}

int UI_MenuBookLayoutKey(void)
{
    return Book_Enabled() ? Book_Side() + 8 * !!book_fixed->integer : 0;
}

// Fixed docks and both horizontal ribbons get a private strip. The menu
// continues to use its usual viewport for layout, hit testing and tooltips.
static float Book_DockScale(int width, int height, float scale)
{
    if (!UI_MenuBookFixed()) return scale;
    const cvar_t *manual = Cvar_FindVar("ui_scale");
    if (manual && manual->value > 0) return scale;
    // Reserve a stable number of physical pixels. The page remains free to
    // choose a different font scale for a compact list or a lengthy editor.
    float density = min(width / (scale*760.f), height / (scale*430.f));
    return 1.f / Q_clipf(floorf(density * 2.f) * .5f, 1.f, 4.f);
}

static int Book_Bands(int height, int line);

vrect_t UI_MenuBookArea(int width, int height, float page_scale)
{
    vrect_t area = {0, 0, width, height};
    if (!Book_Enabled() || (!book_fixed->integer && Book_Side() <= 2)) return area;
    int side = Book_Side();
    float scale = max(MenuColors_Size(MENU_SIZE_ITEM), MenuColors_Size(MENU_SIZE_SELECTED));
    int line = UI_MenuFont_Enabled() ? UI_MenuFont_LineHeight() : CONCHAR_HEIGHT;
    float relative = page_scale / Book_DockScale(width, height, page_scale);
    int row_height = (int)ceilf(line*scale) + 7;
    int bands = Book_Bands(Q_rint(height/relative), row_height);
    int span = side >= 3 ? min(height/3, Q_rint((row_height*bands+12)*relative)) :
                           min(width/3, Q_rint((max(144, Q_rint(176*scale))+8)*relative));
    if (side >= 3) { area.height -= span; if (side == 3) area.y = span; }
    else { area.width -= span; if (side == 1) area.x = span; }
    return area;
}

void UI_MenuBookCanvas(int width, int height) { canvas = UI_MenuBookArea(width, max(1, height - UI_FavoritesFooter()), uis.scale); }

vrect_t UI_MenuBookViewport(void) { return canvas; }

void UI_MenuBookReserveHeader(int height)
{
    canvas.y += height;
    canvas.height -= height;
}

void UI_MenuBookBeginFrame(void)
{
    R_GetPresentationRect(&saved_viewport.x, &saved_viewport.y, &saved_viewport.width, &saved_viewport.height);
    viewport_changed = UI_FavoritesFooter() || canvas.y || (UI_MenuBookLayoutKey() && (Book_Side() >= 3 || book_fixed->integer));
    if (viewport_changed) {
        R_SetPresentationRect(saved_viewport.x + Q_rint(canvas.x / uis.scale),
                              saved_viewport.y + Q_rint(canvas.y / uis.scale),
                              max(1, Q_rint(canvas.width / uis.scale)), max(1, Q_rint(canvas.height / uis.scale)));
    }
}

void UI_MenuBookCapturePage(menuFrameWork_t *menu)
{
    vrect_t page;
    if (menu == uis.activeMenu && Book_PageEnabled() &&
        (book_effect->integer == 1 || book_effect->integer == 2) && Menu_PanelRect(menu, &page))
        R_BookCapture(&page);
}

const char *UI_MenuLinkTarget(menuCommon_t *item)
{
    if (!UI_IsItemSelectable(item))
        return NULL;
    const char *native = UI_OTXBookTarget(item);
    if (native) return native;
    native = UI_CoveringsBookTarget(item);
    if (native) return native;
    if (item->type != MTYPE_ACTION)
        return NULL;

    const char *personal = UI_PersonalMenuLink(item);
    if (personal)
        return personal;

    return UI_ScriptMenuTarget(item);
}

const char *UI_ScriptMenuTarget(const menuCommon_t *item)
{
    if (!UI_IsItemSelectable(item) || item->type != MTYPE_ACTION) return NULL;
    const char *cmd = ((menuAction_t *)item)->cmd;
    if (!cmd)
        return NULL;
    if (!strcmp(cmd, "otx_menu"))
        return "opentdm_x";
    if (strncmp(cmd, "pushmenu ", 9))
        return NULL;
    const char *name = cmd + 9;
    const size_t valid = strspn(name,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");
    return valid && !name[valid] ? name : NULL;
}

/* The displayed trail comes from the same rows that open the pages. The
 * focused row disambiguates two links to one page (e.g. personal groups). */
menuCommon_t *UI_BookSelectedLink(int level)
{
    const menuFrameWork_t *menu = uis.layers[level];
    const menuFrameWork_t *next = level + 1 < uis.menuDepth ? uis.layers[level + 1] : NULL;
    const char *next_name = next ? next->name : NULL;
    menuCommon_t *selected = NULL;
    if (next_name) {
        for (int i = 0; i < menu->nitems; i++) {
            menuCommon_t *item = menu->items[i];
            const char *target = UI_MenuLinkTarget(item);
            if (!target || Q_strcasecmp(target, next_name))
                continue;
            if (!strcmp(target, "otx_page") && !UI_OTXBookMatches(item, next)) continue;
            if (!selected || (item->flags & QMF_HASFOCUS))
                selected = item;
        }
    }

    return selected;
}

// The open page may also offer a quick link already present one level
// above it. Keep the parent tab in place. Never drop a selected link,
// personal group or dynamic target with its own identity.
static bool Book_RepeatedLeaf(int level, const menuCommon_t *item)
{
    if (!level || level+1!=uis.menuDepth) return false;
    const char *dest=UI_ScriptMenuTarget(item);
    if (!dest || !strncmp(dest,"q2prox_personal",strlen("q2prox_personal")) ||
        !strcmp(dest,"opentdm_x")) return false;
    const menuFrameWork_t *parent=uis.layers[level-1];
    if (parent->name && !strcmp(dest,parent->name)) return true;
    for (int j=0;j<parent->nitems;j++) {
        const menuCommon_t *row=parent->items[j];
        const char *other=UI_ScriptMenuTarget(row);
        if (other && !strcmp(other,dest)) return true;
    }
    return false;
}

static void Book_Collect(book_layout_t *layout, int level)
{
    const menuFrameWork_t *menu = uis.layers[level];
    menuCommon_t *selected = UI_BookSelectedLink(level);
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        const char *target = UI_MenuLinkTarget(item);
        if (!target || !Menu_ResolveName(item))
            continue;

        const bool active = item == selected;
        if (!active && Book_RepeatedLeaf(level,item)) continue;
        if (layout->count == tab_capacity) {
            tab_capacity = max(64, tab_capacity * 2);
            tab_buffer = Z_Realloc(tab_buffer, tab_capacity * sizeof(*tab_buffer));
        }
        layout->tabs = tab_buffer;
        int index = layout->count++;
        layout->tabs[index] = (book_tab_t){level, item, target, active};
        if (active) {
            layout->active = index;
            if (!book_fixed->integer) Book_Collect(layout, level + 1);
        }
    }
    /* A page opened by a hotkey or a specialised control can still offer
     * its own bookmarks, even if its parent had no matching link. */
    if (level + 1 < uis.menuDepth && (!selected || book_fixed->integer))
        Book_Collect(layout, level + 1);
}

static int Book_LineHeight(float scale)
{
    const int height = UI_MenuFont_Enabled() ? UI_MenuFont_LineHeight() : CONCHAR_HEIGHT;
    return max(1, (int)ceilf(height * scale));
}

static int Book_Width(void) { return Q_rint(saved_viewport.width * uis.scale); }
static int Book_Height(void) { return Q_rint(saved_viewport.height * uis.scale) - UI_FavoritesFooter(); }

// Horizontal order is left-to-right on each row, then continues on the
// next row. Overflow pages form one horizontally scrollable ribbon.
static int Book_Column(const book_layout_t *l, int index)
{
    if (!l->horizontal) return index;
    return index / l->rows * l->columns + index % l->columns;
}

static int Book_Bands(int height, int line)
{
    return Q_clip(height / max(1, 5 * line), 1, 3);
}

static void Book_Reveal(const book_layout_t *layout, int index)
{
    int column = Book_Column(layout, index);
    int visible = layout->horizontal ? layout->columns : layout->rows;
    if (book_center->integer) book.goal = column - (visible - 1) * .5f;
    else if (column < book.goal) book.goal = column;
    else if (column >= book.goal + visible) book.goal = column - visible + 1;
    book.goal = Q_clipf(book.goal, 0, layout->scroll_limit);
}

static bool Book_Layout(book_layout_t *layout)
{
    if (!Book_Enabled() || !uis.activeMenu || uis.activeMenu->keywait ||
        !Menu_PanelRect(uis.activeMenu, &layout->page))
        return false;
    layout->count = 0;
    layout->active = -1;
    Book_Collect(layout, 0);
    if (!layout->count) return false;

    int width = Book_Width(), height = Book_Height();
    layout->dock_scale = Book_DockScale(width, height, uis.scale);
    float ratio = layout->ratio = layout->dock_scale / uis.scale;
    width = Q_rint(width * ratio);
    height = Q_rint(height * ratio);
    layout->mouse_x = Q_rint((uis.mouseCoords[0]+canvas.x)*ratio);
    layout->mouse_y = Q_rint((uis.mouseCoords[1]+canvas.y)*ratio);
    if (width < 32 || height < 32) return false;
    layout->page.x = Q_rint((layout->page.x+canvas.x)*ratio);
    layout->page.y = Q_rint((layout->page.y+canvas.y)*ratio);
    layout->page.width = Q_rint(layout->page.width*ratio);
    layout->page.height = Q_rint(layout->page.height*ratio);
    const int side = layout->side = Book_Side();
    layout->horizontal = side >= 3;
    layout->left = side == 1;
    layout->compact = false;
    const float scale = max(MenuColors_Size(MENU_SIZE_ITEM), MenuColors_Size(MENU_SIZE_SELECTED));
    const int line = layout->row_height = Book_LineHeight(scale) + 7;
    const int pad = BOOK_MARGIN;
    vrect_t r;
    if (layout->horizontal) {
        const int nav = max(14, line);
        const int span = max(1, width - 2*(pad+nav+2));
        // Fill the viewport independently of how narrow this menu panel is.
        int preferred = max(78, Q_rint(105 * scale));
        layout->columns = min(layout->count, max(1, span / preferred));
        int bands = (layout->count + layout->columns - 1) / layout->columns;
        layout->bands = min(bands, Book_Bands(height, line));
        layout->stride = span / layout->columns;
        layout->rows = layout->bands * layout->columns;
        int y = side == 3 ? pad : height - layout->bands*line - pad;
        r = (vrect_t){(width-layout->columns*layout->stride)/2, y,
                      layout->columns*layout->stride, layout->bands*line};
        int pages = (layout->count + layout->rows - 1) / layout->rows;
        int tail = layout->count - (pages-1)*layout->rows;
        layout->scroll_limit = (pages-1)*layout->columns + min(tail,layout->columns) - layout->columns;
        layout->prev = (vrect_t){r.x-nav-1, y, nav, r.height};
        layout->next = (vrect_t){r.x+r.width+1, y, nav, r.height};
    } else {
        int page_right = layout->page.x + layout->page.width;
        int space = layout->left ? layout->page.x : width - page_right;
        int available = space - pad - BOOK_SIDE_GAP;
        int w = min(available, max(160, Q_rint(176 * scale)));
        int x = layout->left ? layout->page.x - BOOK_SIDE_GAP - w : page_right + BOOK_SIDE_GAP;
        int y = pad;
        int bottom = height - max(pad, Menu_StatusHeightForWidth(uis.activeMenu, uis.width));
        if (book_fixed->integer) {
            w = width - Q_rint(canvas.width*ratio) - pad;
            x = layout->left ? pad : width - pad - w;
            bottom = height - pad;
        } else if (available < max(94, Q_rint(102 * scale))) {
            layout->compact = true;
            w = min(width / 2, max(145, Q_rint(170 * scale)));
            x = layout->left ? pad : width - pad - w;
            y = pad + line + 3;
            layout->toggle = (vrect_t){x, pad, w, line};
        }
        if (bottom - y < line) y = pad;
        layout->stride = line;
        layout->rows = min(layout->count, (bottom - y) / line);
        if (layout->rows < 1) return false;
        layout->scroll_limit = layout->count - layout->rows;
        int rail_height = layout->rows * line;
        // A short floating list belongs beside its page. A scrolling list uses the full strip.
        if (!book_fixed->integer && !layout->compact && !layout->scroll_limit)
            y = Q_clip(layout->page.y + (layout->page.height - rail_height) / 2, y, bottom - rail_height);
        r = (vrect_t){x, y, w, rail_height};
    }
    layout->rail = r;
    int layout_key = UI_MenuBookLayoutKey();
    if (book.layout_key != layout_key || book.centering != !!book_center->integer) {
        book.centering = !!book_center->integer;
        book.reveal_active = true;
        book.layout_key = layout_key;
    }
    if (book.reveal_active) {
        book.cursor = max(0, layout->active);
        Book_Reveal(layout, book.cursor);
        book.reveal_active = false;
    }
    book.cursor = Q_clip(book.cursor, 0, layout->count - 1);
    int last = layout->scroll_limit;
    book.goal = Q_clipf(book.goal, 0, last);
    unsigned now = Sys_Milliseconds(), dt = now - book.last_scroll;
    book.last_scroll = now;
    book.scroll = Q_clipf(book.scroll, 0, last);
    if (!book_center->integer || fabsf(book.scroll-book.goal) < .005f) book.scroll = book.goal;
    else book.scroll += (book.goal - book.scroll) * (1.f - expf(-(float)min(dt, 100u) / 70.f));
    return true;
}

static bool Book_Contains(const book_layout_t *layout, const vrect_t *r)
{
    int mx = layout->mouse_x, my = layout->mouse_y;
    return uis.mouseInside && mx >= r->x && mx < r->x + r->width &&
           my >= r->y && my < r->y + r->height;
}

static vrect_t Book_TabRect(const book_layout_t *layout, int index)
{
    vrect_t r = layout->rail;
    int offset = Q_rint((Book_Column(layout, index) - book.scroll) * layout->stride);
    if (layout->horizontal) {
        r.x += offset; r.width = layout->stride;
        r.y += index % layout->rows / layout->columns * layout->row_height;
        r.height = layout->row_height;
    } else { r.y += offset; r.height = layout->stride; }
    return r;
}

static uint32_t Book_Color(menu_color_role_t role, uint32_t fallback, float opacity)
{
    color_t color = {.u32 = MenuColors_Get(role, fallback)};
    color.u8[3] = Q_rint(color.u8[3] * opacity);
    return color.u32;
}

static const clipRect_t *rail_clip;

static void Book_ScaledLabel(int x, int y, int right, int height, const char *name, bool active, float scale)
{
    if (right <= x || !name || !*name)
        return;
    const int line = Book_LineHeight(scale);
    char shortened[256];
    if (UI_MenuFont_TextWidthScale(name, scale) > right - x) {
        size_t limit = min(strlen(name), sizeof(shortened) - 4);
        do {
            do { limit--; } while (limit && ((unsigned char)name[limit] & 0xc0) == 0x80);
            memcpy(shortened, name, limit);
            memcpy(shortened + limit, "...", 4);
        } while (limit && UI_MenuFont_TextWidthScale(shortened, scale) > right - x);
        name = shortened;
    }
    clipRect_t clip = {.left = x, .top = y, .right = right, .bottom = y + height};
    if (rail_clip) {
        clip.left = max(clip.left, rail_clip->left); clip.right = min(clip.right, rail_clip->right);
        clip.top = max(clip.top, rail_clip->top); clip.bottom = min(clip.bottom, rail_clip->bottom);
        if (clip.left >= clip.right || clip.top >= clip.bottom) return;
    }
    R_SetClipRect(&clip);
    R_SetColor(MenuColors_Get(active ? MENU_COLOR_SELECTED_TEXT : MENU_COLOR_TEXT,
                              MakeColor(242, 244, 248, 255)));
    UI_DrawStyledMenuText(x, y + (height - line) / 2, UI_LEFT, name, scale);
    R_ClearColor();
    R_SetClipRect(rail_clip);
}

static void Book_Label(int x, int y, int right, int height, const char *name, bool active)
{
    Book_ScaledLabel(x, y, right, height, name, active, MenuColors_Size(active ? MENU_SIZE_SELECTED : MENU_SIZE_ITEM));
}

static int Book_Leaves(void)
{
    menuFrameWork_t *menu = uis.activeMenu;
    int children = 0;
    for (int i=0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        const char *target = UI_MenuLinkTarget(item);
        if (!target || (item->name && !Q_stricmp(item->name, "Back"))) continue;
        bool ancestor = false;
        for (int k=0; k < uis.menuDepth; k++) {
            const char *name = uis.layers[k]->name;
            if (name && !Q_stricmp(target,name) && strcmp(target,"otx_page")) ancestor = true;
        }
        if (!ancestor && ++children == 2) break;
    }
    return children;
}

static void Book_DrawEdges(const book_layout_t *layout, float opacity)
{
    const vrect_t *page = &layout->page;
    const int edge = layout->left ? page->x + page->width : page->x;
    const int leaves = Book_Leaves();
    if (!leaves) return;
    const int depth = min(3 * leaves, layout->left ? Book_Width() - edge : edge);
    const int bottom = page->y + page->height;
    const int footer = Menu_StatusHeightForWidth(uis.activeMenu, uis.width);
    const int lower = min(3 * leaves, Book_Height() - footer - bottom);
    if (depth < 1 || page->height < 12)
        return;

    /* Offset leaves and their cast shadow outside the content panel. */
    const uint32_t leaf = Book_Color(MENU_COLOR_PANEL, MakeColor(18, 22, 30, 255), opacity);
    for (int i = depth; i > 0; i--) {
        const int x = layout->left ? edge + i - 1 : edge - i;
        const int y = page->y + i;
        const int h = page->height - 2 * i;
        R_DrawFill32(x, y + 1, 1, h + 1, MakeColor(0, 0, 0, Q_rint(154 * opacity)));
        R_DrawFill32(x, y, 1, h, leaf);
        R_DrawFill32(x, y, 1, h,
            Book_Color(MENU_COLOR_ACCENT,
                       MakeColor(140, 200, 255, i % 3 == 0 ? 82 : 34), opacity));
    }
    for (int i = 0; i < lower; i++) {
        R_DrawFill32(page->x + i, bottom + i, page->width - 2 * i, 1,
            Book_Color(MENU_COLOR_ACCENT,
                       MakeColor(140, 200, 255, i % 3 == 2 ? 52 : 24), opacity));
    }
}

static void Book_DrawTab(int x, int y, int width, int height,
                         bool active, bool hot, float opacity)
{
    if (width < 6 || height < 5)
        return;

    const int a = Q_rint(255 * opacity);
    const int surface = active ? 244 : hot ? 224 : 192;
    const uint32_t face = Book_Color(active || hot ? MENU_COLOR_SELECTION : MENU_COLOR_SECTION,
        active || hot ? MakeColor(58, 91, 133, surface) : MakeColor(34, 44, 60, surface),
        max(0.28f, opacity));
    const uint32_t rim = Book_Color(MENU_COLOR_ACCENT, MakeColor(140, 200, 255, 128),
                                    (active || hot ? 0.95f : 0.44f) * max(0.55f, opacity));

    R_DrawFill32(x + 1, y + 2, width - 1, height, MakeColor(0, 0, 0, a / 2));
    R_DrawFill32(x + 1, y, width - 2, height, face);
    UI_WeatherPanelLight(x+1,y,width-2,height);
    R_DrawFill32(x + 1, y, width - 2, 1, rim);
    R_DrawFill32(x + 1, y + height - 2, width - 2, 2, MakeColor(0, 0, 0, a / 3));
    R_DrawFill32(x, y + 1, 1, height - 2, rim);
    R_DrawFill32(x + width - 1, y + 1, 1, height - 2, rim);
}

void UI_BookDrawButton(vrect_t r, const char *name, bool selected, bool hot, float text_scale)
{
    Book_DrawTab(r.x, r.y, r.width, r.height - 2, selected, hot, UI_MenuAlpha());
    Book_ScaledLabel(r.x + 5, r.y, r.x + r.width - 4, r.height - 2, name, selected, text_scale);
}

// Run the connector behind the title or footer where a dock crosses it.
static void Book_Join(int x, int y, int w, int h, int skip_top, int skip_bottom, uint32_t color)
{
    if (skip_top >= skip_bottom || y + h <= skip_top || y >= skip_bottom) {
        R_DrawFill32(x, y, w, h, color);
        return;
    }
    if (y < skip_top) R_DrawFill32(x, y, w, skip_top-y, color);
    if (y+h > skip_bottom) R_DrawFill32(x, skip_bottom, w, y+h-skip_bottom, color);
}

static void Book_DrawBookmarks(const book_layout_t *layout)
{
    const float opacity = UI_MenuAlpha();
    Book_DrawEdges(layout, opacity);
    const uint32_t accent = MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(140, 200, 255, 255));

    if (layout->compact) {
        const vrect_t *toggle = &layout->toggle;
        R_DrawFill32(toggle->x, toggle->y, toggle->width, toggle->height,
            Book_Color(MENU_COLOR_SECTION, MakeColor(40, 53, 70, 245), max(0.55f, opacity)));
        R_DrawFill32(toggle->x, toggle->y, toggle->width, 1, accent);
        Book_Label(toggle->x + 7, toggle->y, toggle->x + toggle->width - 5, toggle->height,
                   CL_MenuRussianDisplayEnabled() ? "Закладки" : "Bookmarks", book.drawer);
        if (!book.drawer)
            return;
    }

    const vrect_t *rail = &layout->rail;
    const vrect_t *page = &layout->page;
    // A small coloured spine connects the open leaf to its bookmark.
    if (layout->active >= 0 && !layout->compact) {
        vrect_t t = Book_TabRect(layout, layout->active);
        int x = t.x + t.width / 2, y = t.y + t.height / 2;
        uint32_t join = Book_Color(MENU_COLOR_ACCENT, MakeColor(140,200,255,210), .75f);
        if (layout->horizontal && x >= rail->x && x < rail->x + rail->width) {
            int end = layout->side == 3 ? page->y : page->y + page->height;
            int start = layout->side == 3 ? rail->y + rail->height : rail->y;
            int px = Q_clip(x, page->x + 2, page->x + page->width - 2);
            int mid = (start + end) / 2;
            int top, bottom;
            if (layout->side == 3) {
                top = Q_rint(canvas.y*layout->ratio);
                bottom = top + Q_rint((Book_LineHeight(MenuColors_Size(MENU_SIZE_TITLE)) + 5)*layout->ratio);
            } else {
                bottom = Q_rint((canvas.y+canvas.height)*layout->ratio);
                top = bottom - Q_rint(Menu_StatusHeightForWidth(uis.activeMenu, uis.width)*layout->ratio);
            }
            Book_Join(x, min(mid,start), 2, abs(mid-start)+1, top, bottom, join);
            Book_Join(min(px,x), mid, abs(px-x)+2, 2, top, bottom, join);
            Book_Join(px, min(mid,end), 2, abs(mid-end)+1, top, bottom, join);
        } else if (!layout->horizontal && y >= rail->y && y < rail->y + rail->height) {
            int end = layout->left ? page->x : page->x + page->width;
            int start = layout->left ? rail->x + rail->width : rail->x;
            // Reach the visible bookmark face inside the rail's hit rectangle.
            if (!book_fixed->integer) start += layout->left ? -3 : 1;
            int py = Q_clip(y, page->y + 2, page->y + page->height - 2);
            int mid = (start + end) / 2;
            R_DrawFill32(min(mid,start), y, abs(mid-start)+1, 2, join);
            R_DrawFill32(mid, min(py,y), 2, abs(py-y)+2, join);
            R_DrawFill32(min(mid,end), py, abs(mid-end)+1, 2, join);
        }
    }

    clipRect_t clip = {.left=rail->x, .top=rail->y, .right=rail->x + rail->width, .bottom=rail->y + rail->height};
    rail_clip = &clip;
    R_SetClipRect(rail_clip);
    const bool hover = Book_Contains(layout, rail) && !uis.mouseTracker;
    const menuCommon_t *hovered = NULL;
    for (int i = 0; i < layout->count; i++) {
        const book_tab_t *tab = &layout->tabs[i];
        vrect_t t = Book_TabRect(layout, i);
        if (t.x+t.width <= rail->x || t.x >= rail->x+rail->width ||
            t.y+t.height <= rail->y || t.y >= rail->y+rail->height) continue;
        bool hot = hover && Book_Contains(layout, &t);
        if (hot) hovered = tab->item;
        int indent = min(tab->level, 4) * (layout->horizontal ? 2 : BOOK_INDENT);
        t.x += 1; t.width -= 3;
        if (layout->horizontal) { t.y += indent; t.height -= indent; }
        else {
            if (layout->left) t.x += indent;
            t.width -= indent;
        }
        bool focused = book.focus && i == book.cursor;
        Book_DrawTab(t.x, t.y + 1, t.width, t.height - 3, tab->active, hot || focused,
                     max(layout->compact ? .86f : .45f, opacity));
        if (i == layout->active) {
            int left = Q_rint(max(t.x, clip.left) / layout->ratio);
            int top = Q_rint(max(t.y + 1, clip.top) / layout->ratio);
            int right = Q_rint(min(t.x + t.width, clip.right) / layout->ratio);
            int bottom = Q_rint(min(t.y + t.height - 2, clip.bottom) / layout->ratio);
            if (right > left && bottom > top)
                active_tab_face = (vrect_t){left, top, right - left, bottom - top};
        }
        if (i == layout->active || focused) {
            int x = t.x, y = t.y + 2;
            if (layout->side == 1) x += t.width - 3;
            if (layout->side == 3) y += t.height - 6;
            R_DrawFill32(x, y, layout->horizontal ? t.width : 3,
                         layout->horizontal ? 3 : t.height - 5, accent);
        }
        if (focused) {
            R_DrawFill32(t.x + 2,t.y + 2,t.width - 4,1,U32_WHITE);
            R_DrawFill32(t.x + 2,t.y + t.height - 4,t.width - 4,1,U32_WHITE);
        }
        Book_Label(t.x + 6, t.y, t.x + t.width - 5, t.height,
                   Menu_ResolveName(tab->item), tab->active || hot || focused);
    }
    if (layout->rows < layout->count) {
        int length = layout->horizontal ? rail->width : rail->height;
        int thumb = max(6, Q_rint(length * (float)layout->rows / layout->count));
        int offset = Q_rint((length - thumb)*book.scroll/layout->scroll_limit);
        int x = rail->x + (layout->horizontal ? offset : layout->left ? 0 : rail->width-1);
        int y = rail->y + (layout->horizontal ? layout->side == 3 ? 0 : rail->height-1 : offset);
        R_DrawFill32(x,y,layout->horizontal ? thumb : 1,layout->horizontal ? 1 : thumb,accent);
    }
    rail_clip = NULL;
    R_SetClipRect(NULL);

    if (layout->horizontal && layout->scroll_limit > 0) {
        for (int i=0; i<2; i++) {
            const vrect_t *b = i ? &layout->next : &layout->prev;
            bool available = i ? book.goal < layout->scroll_limit : book.goal > 0;
            Book_DrawTab(b->x, b->y, b->width, b->height, false, available && Book_Contains(layout,b), opacity);
            Book_Label(b->x+4,b->y,b->x+b->width-1,b->height,i ? ">" : "<",available);
        }
    }

    static ui_hover_hint_t tooltip;
    UI_DrawHoverHint(&tooltip, (uintptr_t)hovered,
                     hovered ? Menu_ResolveName(hovered) : NULL,
                     Book_Width(), Book_Height(), layout->mouse_x, layout->mouse_y,
                     uis.realtime);
}

static void Book_DrawTransition(void)
{
    if (!book.transitioning || !Book_PageEnabled())
        return;

    const int effect = Q_clip(book_effect->integer, 0, 4);
    const unsigned duration = effect <= 2 ? 510 : 230;
    const unsigned elapsed = Sys_Milliseconds() - book.start;
    if (!effect || elapsed >= duration) {
        book.transitioning = false;
        return;
    }

    vrect_t rect;
    if (!UI_IsMenuPage(uis.activeMenu) ||
        !Menu_PanelRect(uis.activeMenu, &rect))
        return;

    const float t = elapsed / (float)duration;
    const float ease = t * t * (3.f - 2.f * t);
    const float opacity = max(0.5f, UI_MenuAlpha());
    const uint32_t cover = Book_Color(MENU_COLOR_PANEL, MakeColor(18, 22, 30, 255), opacity);

    switch (effect) {
    case 1:
    case 2:
        R_BookTurn(&rect, ease, Book_Side(), book.back, effect == 2, cover);
        break;
    case 3:
        R_DrawFill32(rect.x, rect.y, rect.width, rect.height,
            Book_Color(MENU_COLOR_PANEL, MakeColor(18, 22, 30, 255), opacity * (1.f - ease)));
        break;
    case 4:
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 12; x++) {
                unsigned order = (x * 37 + y * 79 + x * y * 17) & 127;
                if ((float)order / 128.f < ease)
                    continue;
                int x0 = rect.width * x / 12, x1 = rect.width * (x + 1) / 12;
                int y0 = rect.height * y / 8, y1 = rect.height * (y + 1) / 8;
                R_DrawFill32(rect.x + x0, rect.y + y0, x1 - x0, y1 - y0, cover);
            }
        }
        break;
    }
}

void UI_MenuBookDraw(void)
{
    active_tab_face = (vrect_t){0};
    R_BookEndCapture();
    if (uis.activeMenu && Book_PageEnabled())
        Book_DrawTransition();
    if (viewport_changed) R_SetPresentationRect(saved_viewport.x, saved_viewport.y, saved_viewport.width, saved_viewport.height);
    UI_MenuSearchDraw();
    if (!uis.activeMenu || !Book_Enabled()) {
        if (uis.activeMenu && Book_PageEnabled()) {
            book_layout_t root = {.left = Book_Side() == 1};
            if (Menu_PanelRect(uis.activeMenu, &root.page)) Book_DrawEdges(&root, UI_MenuAlpha());
        } else R_BookReset();
        book.focus = false;
        if (!Book_PageEnabled()) book.transitioning = false;
        book.drawer = false;
        return;
    }
    book_layout_t layout;
    if (Book_Layout(&layout)) {
        float page_scale = uis.scale;
        R_SetScale(uis.scale = layout.dock_scale);
        Book_DrawBookmarks(&layout);
        R_SetScale(uis.scale = page_scale);
    }
}

static vrect_t Book_TraceSource(void)
{
    return active_tab_face;
}

static void Book_Activate(const book_layout_t *layout, int index)
{
    const book_tab_t *tab = &layout->tabs[index];
    int level=tab->level;
    if (tab->active) {
        while (uis.menuDepth > level + 2)
            UI_PopMenu();
        UI_TraceStart(Book_TraceSource, NULL);
        book.drawer = book.focus;
        return;
    }

    menuFrameWork_t *owner = uis.layers[level];
    /* Pop can recompose personal rows. Retain semantic identity across it,
     * then run the current item's normal activation and commit path. */
    char target[MAX_QPATH], label[MAX_STRING_CHARS];
    Q_strlcpy(target, tab->target, sizeof(target));
    Q_strlcpy(label, tab->item->name ? tab->item->name : "", sizeof(label));
    const int id = tab->item->id;
    if (!UI_OTXBookTarget(tab->item) && !UI_CoveringsBookTarget(tab->item) && !UI_FindMenu(target))
        return;

    while (uis.menuDepth > level + 1)
        UI_PopMenu();

    for (int i = 0; i < owner->nitems; i++) {
        menuCommon_t *item = owner->items[i];
        const char *current = UI_MenuLinkTarget(item);
        if (!current || Q_strcasecmp(current, target) || item->id != id ||
            strcmp(item->name ? item->name : "", label))
            continue;
        Menu_SetFocus(item);
        book.drawer = book.focus;
        UI_TraceLink(Book_TraceSource,target);
        if (!UI_OTXBookOpenTable(item)) UI_StartSound(Menu_SelectItem(owner));
        return;
    }
}

bool UI_MenuBookDrawerAtCursor(void)
{
    book_layout_t layout;
    return book.drawer && Book_Layout(&layout) && layout.compact &&
           (Book_Contains(&layout, &layout.toggle) || Book_Contains(&layout, &layout.rail));
}

int UI_BookObstacles(vrect_t out[4])
{
    book_layout_t l;
    int n = 0;
    if (!Book_Layout(&l)) return 0;
    if (l.compact) out[n++] = l.toggle;
    if (!l.compact || book.drawer) out[n++] = l.rail;
    if (l.horizontal && l.scroll_limit > 0) {
        out[n++] = l.prev;
        out[n++] = l.next;
    }
    if (!l.compact && l.active >= 0) {
        // Leave the connection between the selected tab and its page visible.
        vrect_t t = Book_TabRect(&l,l.active);
        int x = t.x+t.width/2, y = t.y+t.height/2;
        if (x >= l.rail.x && x < l.rail.x+l.rail.width && y >= l.rail.y && y < l.rail.y+l.rail.height) {
            int px = Q_clip(x,l.page.x+2,l.page.x+l.page.width-2);
            int py = Q_clip(y,l.page.y+2,l.page.y+l.page.height-2);
            if (l.horizontal) {
                y = l.side == 3 ? l.rail.y+l.rail.height : l.rail.y;
                py = l.side == 3 ? l.page.y : l.page.y+l.page.height;
            } else {
                x = l.left ? l.rail.x+l.rail.width : l.rail.x;
                px = l.left ? l.page.x : l.page.x+l.page.width;
            }
            out[n++] = (vrect_t){min(x,px),min(y,py),abs(x-px)+2,abs(y-py)+2};
        }
    }
    for (int i = 0; i < n; i++) {
        vrect_t r = out[i];
        out[i].x = (int)floorf(r.x / l.ratio);
        out[i].y = (int)floorf(r.y / l.ratio);
        out[i].width = (int)ceilf((r.x + r.width) / l.ratio) - out[i].x;
        out[i].height = (int)ceilf((r.y + r.height) / l.ratio) - out[i].y;
    }
    return n;
}

void UI_BookClickTab(int index)
{
    book_layout_t l;
    if (!Book_Layout(&l) || index < 0 || index >= l.count) return;
    vrect_t r = Book_TabRect(&l, index);
    if (Book_Contains(&l, &l.rail) && Book_Contains(&l, &r)) Book_Activate(&l,index);
}

bool UI_MenuBookKey(int key)
{
    book_layout_t layout;
    if (!Book_Layout(&layout)) return false;
    static const int toward[] = {0, K_LEFTARROW, K_RIGHTARROW, K_UPARROW, K_DOWNARROW};
    static const int away[] = {0, K_RIGHTARROW, K_LEFTARROW, K_DOWNARROW, K_UPARROW};
    bool ctrl = Key_IsDown(K_CTRL);
    if (ctrl && key == toward[layout.side]) {
        if (!book.focus) {
            book.focus = book.drawer = true;
            book.cursor = max(0, layout.active);
            Book_Reveal(&layout, book.cursor);
            UI_StartSound(QMS_MOVE);
        }
        return true;
    }
    // Consume repeats of the return chord after focus reaches a slider.
    if ((ctrl && key == away[layout.side]) || (book.focus && key == K_ESCAPE)) {
        book.focus = book.drawer = false;
        return true;
    }
    if (ctrl && key == K_TAB) {
        int step = Key_IsDown(K_SHIFT) ? -1 : 1;
        int index = layout.active < 0 ? (step < 0 ? layout.count-1 : 0) :
                    (layout.active + step + layout.count) % layout.count;
        Book_Activate(&layout,index);
        return true;
    }
    if (book.focus && key < K_MOUSEFIRST) {
        if (key == K_ENTER || key == K_KP_ENTER) {
            Book_Activate(&layout,book.cursor);
        } else {
            int prev = layout.horizontal ? K_LEFTARROW : K_UPARROW;
            int next = layout.horizontal ? K_RIGHTARROW : K_DOWNARROW;
            if (key != prev && key != next) return true;
            book.cursor = Q_clip(book.cursor + (key == prev ? -1 : 1), 0, layout.count - 1);
            Book_Reveal(&layout, book.cursor);
            UI_StartSound(QMS_MOVE);
        }
        return true;
    }
    if (layout.compact && key == K_MOUSE1 && Book_Contains(&layout, &layout.toggle)) {
        book.drawer = !book.drawer;
        book.focus = false;
        UI_StartSound(QMS_MOVE);
        return true;
    }
    if (layout.compact && !book.drawer) return false;
    if (layout.compact && key == K_ESCAPE) {
        book.drawer = book.focus = false;
        return true;
    }
    if (key == K_MOUSE1 && layout.horizontal && layout.scroll_limit > 0 &&
        (Book_Contains(&layout,&layout.prev) || Book_Contains(&layout,&layout.next))) {
        int step = Book_Contains(&layout,&layout.prev) ? -layout.columns : layout.columns;
        book.goal = Q_clipf(book.goal + step, 0, layout.scroll_limit);
        return true;
    }
    if (!Book_Contains(&layout, &layout.rail)) {
        if (key == K_MOUSE1) book.focus = book.drawer = false;
        return false;
    }
    if (key == K_MWHEELUP || key == K_MWHEELDOWN) {
        book.goal = Q_clipf(book.goal + (key == K_MWHEELUP ? -1 : 1), 0, layout.scroll_limit);
        return true;
    }
    if (key == K_MOUSE1) {
        for (int i=0; i < layout.count; i++) {
            vrect_t t = Book_TabRect(&layout,i);
            if (Book_Contains(&layout, &t)) {
                book.focus = false;
                if (!UI_FavoritesStartTab(i, layout.tabs[i].level, layout.tabs[i].item))
                    Book_Activate(&layout,i);
                break;
            }
        }
        return true;
    }
    return false;
}

void UI_MenuBookInfo(void)
{
    book_layout_t l;
    if (uis.activeMenu) Com_Printf("UI_BOOK_STATE ribbon=%d leaves=%d\n", Book_Enabled(), Book_Leaves());
    if (Book_Layout(&l)) {
        Com_Printf("UI_BOOK side=%d rail=%d,%d,%d,%d tabs=%d active=%d cursor=%d focus=%d scroll=%.2f target=%.2f active_name=%s cursor_name=%s\n",
                   l.side,l.rail.x,l.rail.y,l.rail.width,l.rail.height,l.count,l.active,book.cursor,book.focus,book.scroll,book.goal,
                   l.active >= 0 ? Menu_ResolveName(l.tabs[l.active].item) : "-", Menu_ResolveName(l.tabs[book.cursor].item));
        if (S_QualificationFixtures() && !strcmp(Cmd_Argv(1),"favorites")) {
            for (int i=0; i<l.count; i++) {
                vrect_t r = Book_TabRect(&l,i);
                int x = r.x + r.width/2, y = r.y + r.height/2;
                if (x < l.rail.x || x >= l.rail.x+l.rail.width || y < l.rail.y || y >= l.rail.y+l.rail.height) continue;
                Com_Printf("UI_TAB %d level=%d point=%d,%d target=%s\n",i,l.tabs[i].level,
                           scr_present.x+Q_rint(x/l.dock_scale),scr_present.y+Q_rint(y/l.dock_scale),l.tabs[i].target);
            }
        }
    }
}
